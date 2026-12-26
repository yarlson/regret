/*
 * REGRET runtime: terms, ground-term input, execution modes and the boundary
 * with the outside world (SPEC.md sections 4 and 5).
 *
 * Nothing here recurses over a term: every walk uses a heap stack (or, for
 * destruction, the term's own child slots), so depth is bounded by memory.
 */
#if !defined(__APPLE__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif

#include "regret_rt.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    STATUS_OK = 0,
    STATUS_USAGE = 2,
    STATUS_INPUT = 3,
    STATUS_LIMIT = 4,
    STATUS_WORLD = 5,
    STATUS_FAULT = 8
};

#define MAX_NAME 255u
#define MAX_ARITY 255u
#define DEFAULT_MAX_DEPTH 1000000u
#define DEFAULT_LIMIT 1000000u
#define DEFAULT_OUTBOX_TIMEOUT_MS 30000u

/* ------------------------------------------------------------ allocation -- */

static struct {
    uint64_t total_allocs;
    uint64_t total_frees;
    uint64_t live_nodes;
    uint64_t peak_live_nodes;
} audit;

/* Test hook: the N-th shell malloc fails (REGRET_FAIL_ALLOC_AT=N). */
static uint64_t shell_mallocs;
static uint64_t fail_alloc_at;

static Term *shell_malloc(uint32_t arity) {
    shell_mallocs++;
    if (fail_alloc_at != 0 && shell_mallocs == fail_alloc_at) {
        return NULL;
    }
    Term *t = malloc(sizeof(Term) + (size_t)arity * sizeof(Term *));
    if (t == NULL) {
        return NULL;
    }
    audit.total_allocs++;
    audit.live_nodes++;
    if (audit.live_nodes > audit.peak_live_nodes) {
        audit.peak_live_nodes = audit.live_nodes;
    }
    return t;
}

#define POOL_CAPACITY 8u

static Term *pool[POOL_CAPACITY];
static uint32_t pool_len;

void rt_free_shell(Term *t) {
    if (t == NULL) {
        return;
    }
    audit.total_frees++;
    audit.live_nodes--;
    free(t);
}

void rt_release_reserved(void) {
    while (pool_len > 0) {
        rt_free_shell(pool[--pool_len]);
    }
}

int rt_reserve(uint32_t arity, uint32_t count) {
    if (count > POOL_CAPACITY - pool_len) {
        return 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        Term *t = shell_malloc(arity);
        if (t == NULL) {
            rt_release_reserved();
            return 0;
        }
        t->sym = 0;
        t->arity = arity;
        pool[pool_len++] = t;
    }
    return 1;
}

Term *rt_alloc(uint32_t sym, uint32_t arity) {
    Term *t = NULL;
    for (uint32_t i = pool_len; i > 0; i--) {
        if (pool[i - 1]->arity == arity) {
            t = pool[i - 1];
            pool[i - 1] = pool[--pool_len];
            break;
        }
    }
    if (t == NULL) {
        t = shell_malloc(arity);
        if (t == NULL) {
            return NULL;
        }
    }
    t->sym = sym;
    t->arity = arity;
    for (uint32_t i = 0; i < arity; i++) {
        t->child[i] = NULL;
    }
    return t;
}

/*
 * Frees a tree without any memory of its own: the child slot just descended
 * through holds the way back to the parent, and `arity` counts the children
 * still to be freed.
 */
void rt_destroy(Term *t) {
    Term *parent = NULL;
    Term *current = t;
    while (current != NULL) {
        if (current->arity > 0) {
            uint32_t last = current->arity - 1;
            Term *child = current->child[last];
            if (child == NULL) {
                current->arity = last;
                continue;
            }
            current->child[last] = parent;
            parent = current;
            current = child;
            continue;
        }
        rt_free_shell(current);
        current = parent;
        if (current != NULL) {
            uint32_t last = current->arity - 1;
            parent = current->child[last];
            current->arity = last;
        }
    }
}

/* -------------------------------------------------------- growable memory -- */

/*
 * Ensures room for `need` elements. Returns the array, moved if it had to grow,
 * or NULL if memory is exhausted, leaving `items` and `capacity` as they were.
 */
static void *reserve_items(void *items, size_t *capacity, size_t need, size_t width) {
    if (items != NULL && need <= *capacity) {
        return items;
    }
    size_t next = *capacity == 0 ? 32 : *capacity;
    while (next < need) {
        if (next > SIZE_MAX / 2) {
            return NULL;
        }
        next *= 2;
    }
    if (next > SIZE_MAX / width) {
        return NULL;
    }
    void *grown = realloc(items, next * width);
    if (grown == NULL) {
        return NULL;
    }
    *capacity = next;
    return grown;
}

typedef struct {
    char *data;
    size_t len;
    size_t capacity;
} Buffer;

static int buffer_put(Buffer *b, const char *bytes, size_t len) {
    char *data = reserve_items(b->data, &b->capacity, b->len + len + 1, 1);
    if (data == NULL) {
        return 0;
    }
    b->data = data;
    if (len > 0) {
        memcpy(b->data + b->len, bytes, len);
    }
    b->len += len;
    b->data[b->len] = '\0';
    return 1;
}

static void buffer_free(Buffer *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->capacity = 0;
}

/* ----------------------------------------------------------------- symbols -- */

typedef struct {
    const char *name;
    char *owned; /* set for names first seen in runtime input */
    uint32_t arity;
    int arity_known;
    const char *label; /* source of the first use */
    uint32_t line;
    uint32_t col;
} Symbol;

static struct {
    Symbol *items; /* symbol id n is items[n - 1] */
    size_t len;
    size_t capacity;
    uint32_t *slots; /* open addressing over ids; 0 is empty */
    size_t slot_count;
} table;

static const char *source_label; /* regret_source_name, or --source-name */

static uint64_t hash_name(const char *name) {
    uint64_t h = 1469598103934665603u;
    for (const unsigned char *p = (const unsigned char *)name; *p != 0; p++) {
        h = (h ^ *p) * 1099511628211u;
    }
    return h;
}

static void place_symbol(uint32_t id) {
    size_t at = (size_t)hash_name(table.items[id - 1].name) & (table.slot_count - 1);
    while (table.slots[at] != 0) {
        at = (at + 1) & (table.slot_count - 1);
    }
    table.slots[at] = id;
}

static uint32_t find_symbol(const char *name) {
    if (table.slot_count == 0) {
        return 0;
    }
    size_t at = (size_t)hash_name(name) & (table.slot_count - 1);
    while (table.slots[at] != 0) {
        uint32_t id = table.slots[at];
        if (strcmp(table.items[id - 1].name, name) == 0) {
            return id;
        }
        at = (at + 1) & (table.slot_count - 1);
    }
    return 0;
}

/* Appends `symbol` and indexes it; returns its id, or 0 on exhaustion. */
static uint32_t add_symbol(Symbol symbol) {
    if (table.len >= UINT32_MAX - 1) {
        return 0;
    }
    Symbol *items = reserve_items(table.items, &table.capacity, table.len + 1, sizeof(Symbol));
    if (items == NULL) {
        return 0;
    }
    table.items = items;
    if ((table.len + 1) * 2 > table.slot_count) {
        size_t next = table.slot_count == 0 ? 64 : table.slot_count * 2;
        uint32_t *slots = calloc(next, sizeof(uint32_t));
        if (slots == NULL) {
            return 0;
        }
        free(table.slots);
        table.slots = slots;
        table.slot_count = next;
        for (size_t i = 0; i < table.len; i++) {
            place_symbol((uint32_t)(i + 1));
        }
    }
    table.items[table.len++] = symbol;
    uint32_t id = (uint32_t)table.len;
    place_symbol(id);
    return id;
}

static int load_static_symbols(void) {
    for (uint32_t i = 0; i < regret_symbol_count; i++) {
        const RegretSymbol *s = &regret_symbols[i];
        Symbol symbol = {s->name, NULL, s->arity, 1, source_label, s->first_line, s->first_col};
        if (add_symbol(symbol) != i + 1) {
            return 0;
        }
    }
    return 1;
}

static void free_symbols(void) {
    for (size_t i = 0; i < table.len; i++) {
        free(table.items[i].owned);
    }
    free(table.items);
    free(table.slots);
    memset(&table, 0, sizeof(table));
}

/* ---------------------------------------------------------------- printing -- */

typedef struct {
    FILE *file;     /* write here, or */
    Buffer *buffer; /* collect here */
    int failed;
} Sink;

static void sink_put(Sink *sink, const char *bytes, size_t len) {
    if (sink->file != NULL) {
        if (fwrite(bytes, 1, len, sink->file) != len) {
            sink->failed = 1;
        }
    } else if (!buffer_put(sink->buffer, bytes, len)) {
        sink->failed = 1;
    }
}

static void sink_text(Sink *sink, const char *text) {
    sink_put(sink, text, strlen(text));
}

static int is_name_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int is_name_byte(unsigned char c) {
    return is_name_start(c) || c == '_';
}

static int is_bare_name(const char *name) {
    if (!is_name_start((unsigned char)name[0])) {
        return 0;
    }
    size_t i = 1;
    while (is_name_byte((unsigned char)name[i])) {
        i++;
    }
    return name[i] == '\0' && i <= MAX_NAME;
}

static void sink_name(Sink *sink, uint32_t sym) {
    const char *name = table.items[sym - 1].name;
    if (is_bare_name(name)) {
        sink_text(sink, name);
        return;
    }
    sink_put(sink, "\"", 1);
    const char *chunk = name;
    const char *p = name;
    for (; *p != '\0'; p++) {
        const char *escape = *p == '"'    ? "\\\""
                             : *p == '\\' ? "\\\\"
                             : *p == '\n' ? "\\n"
                             : *p == '\t' ? "\\t"
                                          : NULL;
        if (escape != NULL) {
            sink_put(sink, chunk, (size_t)(p - chunk));
            sink_put(sink, escape, 2);
            chunk = p + 1;
        }
    }
    sink_put(sink, chunk, (size_t)(p - chunk));
    sink_put(sink, "\"", 1);
}

typedef struct {
    const Term *term;
    uint32_t next;
} PrintFrame;

/* Writes the canonical form of `term`; returns 0 if it could not be completed. */
static int term_write(Sink *sink, const Term *term) {
    PrintFrame *stack = NULL;
    size_t len = 0;
    size_t capacity = 0;
    int ok = 1;
    const Term *node = term;
    for (;;) {
        if (node != NULL) {
            sink_name(sink, node->sym);
            if (node->arity > 0) {
                PrintFrame *grown = reserve_items(stack, &capacity, len + 1, sizeof(PrintFrame));
                if (grown == NULL) {
                    ok = 0;
                    break;
                }
                stack = grown;
                sink_put(sink, "(", 1);
                stack[len].term = node;
                stack[len].next = 0;
                len++;
            }
            node = NULL;
        }
        if (len == 0) {
            break;
        }
        PrintFrame *top = &stack[len - 1];
        if (top->next == top->term->arity) {
            sink_put(sink, ")", 1);
            len--;
            continue;
        }
        if (top->next > 0) {
            sink_put(sink, ", ", 2);
        }
        node = top->term->child[top->next++];
    }
    free(stack);
    return ok && !sink->failed;
}

static int print_line(FILE *file, const Term *term) {
    Sink sink = {file, NULL, 0};
    int ok = term_write(&sink, term);
    if (!ok) {
        sink_text(&sink, "<the rest of the term could not be written>");
    }
    sink_put(&sink, "\n", 1);
    return ok && !sink.failed;
}

/* ------------------------------------------------- equality and deep copy -- */

typedef struct {
    const Term *left;
    const Term *right;
} TermPair;

/* 1 if equal, 0 if not, -1 if memory ran out. */
static int term_equal(const Term *left, const Term *right) {
    size_t len = 0;
    size_t capacity = 0;
    int result = 1;
    TermPair *stack = reserve_items(NULL, &capacity, 1, sizeof(TermPair));
    if (stack == NULL) {
        return -1;
    }
    stack[len].left = left;
    stack[len].right = right;
    len++;
    while (len > 0 && result == 1) {
        TermPair pair = stack[--len];
        if (pair.left->sym != pair.right->sym || pair.left->arity != pair.right->arity) {
            result = 0;
            break;
        }
        TermPair *grown = reserve_items(stack, &capacity, len + pair.left->arity, sizeof(TermPair));
        if (grown == NULL) {
            result = -1;
            break;
        }
        stack = grown;
        for (uint32_t i = 0; i < pair.left->arity; i++) {
            stack[len].left = pair.left->child[i];
            stack[len].right = pair.right->child[i];
            len++;
        }
    }
    free(stack);
    return result;
}

typedef struct {
    const Term *source;
    Term **into;
} CloneTask;

/* A deep copy, or NULL with nothing leaked if memory ran out. */
static Term *term_clone(const Term *term) {
    size_t len = 0;
    size_t capacity = 0;
    Term *root = NULL;
    CloneTask *stack = reserve_items(NULL, &capacity, 1, sizeof(CloneTask));
    if (stack == NULL) {
        return NULL;
    }
    stack[len].source = term;
    stack[len].into = &root;
    len++;
    while (len > 0) {
        CloneTask task = stack[--len];
        Term *copy = rt_alloc(task.source->sym, task.source->arity);
        CloneTask *grown =
            copy == NULL ? NULL : reserve_items(stack, &capacity, len + copy->arity, sizeof(CloneTask));
        if (grown == NULL) {
            rt_free_shell(copy);
            rt_destroy(root);
            root = NULL;
            break;
        }
        stack = grown;
        *task.into = copy;
        for (uint32_t i = 0; i < copy->arity; i++) {
            stack[len].source = task.source->child[i];
            stack[len].into = &copy->child[i];
            len++;
        }
    }
    free(stack);
    return root;
}

/* ------------------------------------------------------- ground-term input -- */

typedef enum { TOKEN_NAME, TOKEN_QUOTED, TOKEN_OPEN, TOKEN_CLOSE, TOKEN_COMMA, TOKEN_END } TokenKind;

typedef struct {
    TokenKind kind;
    uint32_t line;
    uint32_t col;
    char name[MAX_NAME + 1];
} Token;

typedef struct {
    const char *label;
    const char *text;
    size_t len;
    size_t at;
    uint32_t line;
    uint32_t col;
} Scanner;

static void input_error(const char *label, uint32_t line, uint32_t col, const char *message, const char *hint) {
    fprintf(stderr, "error[E010] incoherent statement\n\n  %s\n", message);
    if (hint != NULL) {
        fprintf(stderr, "\n  hint: %s\n", hint);
    }
    fprintf(stderr, "\n  at %s:%u:%u\n", label, line, col);
}

/* Consumes one byte; columns count characters, not bytes. */
static void advance_byte(Scanner *s) {
    unsigned char c = (unsigned char)s->text[s->at++];
    if (c == '\n') {
        s->line++;
        s->col = 1;
    } else if (s->at >= s->len || ((unsigned char)s->text[s->at] & 0xC0) != 0x80) {
        s->col++;
    }
}

static void skip_trivia(Scanner *s) {
    while (s->at < s->len) {
        char c = s->text[s->at];
        if (c == '#') {
            while (s->at < s->len && s->text[s->at] != '\n') {
                advance_byte(s);
            }
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            advance_byte(s);
        } else {
            return;
        }
    }
}

static int valid_utf8(const unsigned char *p, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = p[i];
        size_t width;
        uint32_t value;
        uint32_t least;
        if (c < 0x80) {
            i++;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            width = 2;
            value = c & 0x1Fu;
            least = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            width = 3;
            value = c & 0x0Fu;
            least = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            width = 4;
            value = c & 0x07u;
            least = 0x10000;
        } else {
            return 0;
        }
        if (width > len - i) {
            return 0;
        }
        for (size_t k = 1; k < width; k++) {
            if ((p[i + k] & 0xC0) != 0x80) {
                return 0;
            }
            value = (value << 6) | (p[i + k] & 0x3Fu);
        }
        if (value < least || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
            return 0;
        }
        i += width;
    }
    return 1;
}

static int scan_quoted(Scanner *s, Token *token) {
    size_t n = 0;
    advance_byte(s);
    for (;;) {
        if (s->at >= s->len) {
            input_error(s->label, token->line, token->col, "This quoted name never ends.", NULL);
            return 0;
        }
        char c = s->text[s->at];
        if (c == '"') {
            break;
        }
        if (c == '\0') {
            input_error(s->label, s->line, s->col, "A quoted name cannot contain NUL.", NULL);
            return 0;
        }
        if (c == '\\') {
            char e = s->at + 1 < s->len ? s->text[s->at + 1] : '\0';
            if (e == '"' || e == '\\') {
                c = e;
            } else if (e == 'n') {
                c = '\n';
            } else if (e == 't') {
                c = '\t';
            } else {
                input_error(s->label, s->line, s->col, "Unknown escape. Only \\\" \\\\ \\n and \\t exist.", NULL);
                return 0;
            }
            advance_byte(s);
        }
        advance_byte(s);
        if (n == MAX_NAME) {
            input_error(s->label, token->line, token->col, "A quoted name is at most 255 bytes long.", NULL);
            return 0;
        }
        token->name[n++] = c;
    }
    advance_byte(s);
    token->name[n] = '\0';
    if (!valid_utf8((const unsigned char *)token->name, n)) {
        input_error(s->label, token->line, token->col, "This quoted name is not UTF-8 text.", NULL);
        return 0;
    }
    token->kind = TOKEN_QUOTED;
    return 1;
}

static int next_token(Scanner *s, Token *token) {
    skip_trivia(s);
    token->line = s->line;
    token->col = s->col;
    token->name[0] = '\0';
    if (s->at >= s->len) {
        token->kind = TOKEN_END;
        return 1;
    }
    unsigned char c = (unsigned char)s->text[s->at];
    char next = s->at + 1 < s->len ? s->text[s->at + 1] : '\0';
    if (c == '(' || c == ')' || c == ',') {
        token->kind = c == '(' ? TOKEN_OPEN : c == ')' ? TOKEN_CLOSE : TOKEN_COMMA;
        advance_byte(s);
        return 1;
    }
    if (c == '"') {
        return scan_quoted(s, token);
    }
    if (is_name_byte(c)) {
        size_t n = 0;
        while (s->at < s->len && is_name_byte((unsigned char)s->text[s->at])) {
            if (n == MAX_NAME) {
                input_error(s->label, token->line, token->col, "Names are at most 255 bytes long.", NULL);
                return 0;
            }
            token->name[n++] = s->text[s->at];
            advance_byte(s);
        }
        token->name[n] = '\0';
        if (strcmp(token->name, "_") == 0) {
            input_error(s->label, token->line, token->col, "A bare `_` names nothing.", "You are asking me to forget.");
            return 0;
        }
        if (token->name[0] == '_') {
            input_error(s->label, token->line, token->col, "Names start with a letter or digit.", NULL);
            return 0;
        }
        token->kind = TOKEN_NAME;
        return 1;
    }
    if (c == '$') {
        input_error(s->label, token->line, token->col, "An input term states facts; it has no variables.", NULL);
    } else if (c == '-' && next == '>') {
        input_error(s->label, token->line, token->col, "`->` only goes one way. An input is one term.",
                    "And how do we get back?");
    } else if (c == '=') {
        input_error(s->label, token->line, token->col, "`=` is not part of REGRET.",
                    "Nothing is assigned here. Things only become.");
    } else if (c == '<') {
        input_error(s->label, token->line, token->col, "An input is one term, not a rule.", NULL);
    } else {
        input_error(s->label, token->line, token->col, "Unexpected character.", NULL);
    }
    return 0;
}

/* One mention of a name, in the order written. */
typedef struct {
    uint32_t sym;
    uint32_t arity;
    uint32_t line;
    uint32_t col;
} Use;

typedef struct {
    size_t use;
    size_t base; /* index of the first argument on the value stack */
} OpenTerm;

typedef struct {
    Term **values;
    size_t values_len;
    size_t values_capacity;
    OpenTerm *open;
    size_t open_len;
    size_t open_capacity;
    Use *uses;
    size_t uses_len;
    size_t uses_capacity;
} Parser;

static uint32_t max_depth = DEFAULT_MAX_DEPTH;

/* Finds or declares a symbol first mentioned in runtime input. */
static uint32_t intern_input(const char *name, const char *label, uint32_t line, uint32_t col) {
    uint32_t id = find_symbol(name);
    if (id != 0) {
        return id;
    }
    size_t len = strlen(name) + 1;
    char *owned = malloc(len);
    if (owned == NULL) {
        return 0;
    }
    memcpy(owned, name, len);
    Symbol symbol = {owned, owned, 0, 0, label, line, col};
    id = add_symbol(symbol);
    if (id == 0) {
        free(owned);
    }
    return id;
}

/* Builds the node for use `index` from the arguments stacked above `base`. */
static int close_term(Parser *p, size_t index, size_t base) {
    size_t arity = p->values_len - base;
    Term *node = rt_alloc(p->uses[index].sym, (uint32_t)arity);
    Term **values =
        node == NULL ? NULL : reserve_items(p->values, &p->values_capacity, base + 1, sizeof(Term *));
    if (values == NULL) {
        rt_free_shell(node);
        return 0;
    }
    p->values = values;
    for (size_t i = 0; i < arity; i++) {
        node->child[i] = p->values[base + i];
    }
    p->uses[index].arity = (uint32_t)arity;
    p->values[base] = node;
    p->values_len = base + 1;
    return 1;
}

static int out_of_memory_reading(void) {
    fprintf(stderr, "regret: out of memory while reading the term.\n");
    return STATUS_FAULT;
}

/* The grammar `ground_term EOF`, with an explicit stack of open constructors. */
static int parse_tokens(Parser *p, Scanner *s) {
    Token token;
    if (!next_token(s, &token)) {
        return STATUS_INPUT;
    }
    for (;;) {
        if (token.kind != TOKEN_NAME && token.kind != TOKEN_QUOTED) {
            input_error(s->label, token.line, token.col, "Expected a term.", NULL);
            return STATUS_INPUT;
        }
        uint32_t sym = intern_input(token.name, s->label, token.line, token.col);
        Use *uses = sym == 0 ? NULL : reserve_items(p->uses, &p->uses_capacity, p->uses_len + 1, sizeof(Use));
        if (uses == NULL) {
            return out_of_memory_reading();
        }
        p->uses = uses;
        size_t use = p->uses_len++;
        p->uses[use] = (Use){sym, 0, token.line, token.col};
        int quoted = token.kind == TOKEN_QUOTED;
        if (!next_token(s, &token)) {
            return STATUS_INPUT;
        }
        if (token.kind == TOKEN_OPEN) {
            if (quoted) {
                input_error(s->label, token.line, token.col, "A quoted name is only a name; it takes no arguments.",
                            NULL);
                return STATUS_INPUT;
            }
            if (p->open_len >= max_depth) {
                input_error(s->label, token.line, token.col, "This term nests too deeply.", NULL);
                return STATUS_INPUT;
            }
            OpenTerm *open = reserve_items(p->open, &p->open_capacity, p->open_len + 1, sizeof(OpenTerm));
            if (open == NULL) {
                return out_of_memory_reading();
            }
            p->open = open;
            p->open[p->open_len++] = (OpenTerm){use, p->values_len};
            if (!next_token(s, &token)) {
                return STATUS_INPUT;
            }
            if (token.kind == TOKEN_CLOSE) {
                input_error(s->label, token.line, token.col,
                            "An empty argument list. With nothing to say, leave out the parentheses.", NULL);
                return STATUS_INPUT;
            }
            continue;
        }
        if (!close_term(p, use, p->values_len)) {
            return out_of_memory_reading();
        }
        /* A term is complete: close as many constructors as end here. */
        while (p->open_len > 0 && token.kind == TOKEN_CLOSE) {
            OpenTerm open = p->open[--p->open_len];
            if (!close_term(p, open.use, open.base)) {
                return out_of_memory_reading();
            }
            if (!next_token(s, &token)) {
                return STATUS_INPUT;
            }
        }
        if (p->open_len == 0) {
            if (token.kind != TOKEN_END) {
                input_error(s->label, token.line, token.col, "Expected one term, but something follows it.", NULL);
                return STATUS_INPUT;
            }
            return STATUS_OK;
        }
        if (token.kind != TOKEN_COMMA) {
            input_error(s->label, token.line, token.col, "Expected `,` or `)`.", NULL);
            return STATUS_INPUT;
        }
        if (!next_token(s, &token)) {
            return STATUS_INPUT;
        }
        if (token.kind == TOKEN_CLOSE) {
            input_error(s->label, token.line, token.col, "A trailing comma. Finish the thought or remove it.", NULL);
            return STATUS_INPUT;
        }
        if (p->values_len - p->open[p->open_len - 1].base >= MAX_ARITY) {
            input_error(s->label, token.line, token.col, "A constructor takes at most 255 arguments.", NULL);
            return STATUS_INPUT;
        }
    }
}

/* One name, one arity, across the program and its input. */
static int check_arities(const Parser *p, const char *label) {
    for (size_t i = 0; i < p->uses_len; i++) {
        const Use *use = &p->uses[i];
        Symbol *symbol = &table.items[use->sym - 1];
        if (!symbol->arity_known) {
            symbol->arity = use->arity;
            symbol->arity_known = 1;
        } else if (symbol->arity != use->arity) {
            fprintf(stderr, "error[E005] inconsistent identity\n\n  %s previously had %u argument%s (at ",
                    symbol->name, symbol->arity, symbol->arity == 1 ? "" : "s");
            if (symbol->line == 0) {
                fprintf(stderr, "<world>:0:0");
            } else {
                fprintf(stderr, "%s:%u:%u", symbol->label, symbol->line, symbol->col);
            }
            fprintf(stderr, ").\n  Here it has %u.\n\n  People change. Constructor arities do not.\n\n  at %s:%u:%u\n",
                    use->arity, label, use->line, use->col);
            return STATUS_INPUT;
        }
    }
    return STATUS_OK;
}

/* Parses one ground term. `label` must outlive the run. */
static int parse_term(const char *label, const char *text, size_t len, Term **out) {
    Scanner scanner = {label, text, len, 0, 1, 1};
    Parser parser;
    memset(&parser, 0, sizeof(parser));
    int status = parse_tokens(&parser, &scanner);
    if (status == STATUS_OK) {
        status = check_arities(&parser, label);
    }
    if (status == STATUS_OK) {
        *out = parser.values[0];
        parser.values_len = 0;
    }
    for (size_t i = 0; i < parser.values_len; i++) {
        rt_destroy(parser.values[i]);
    }
    free(parser.values);
    free(parser.open);
    free(parser.uses);
    return status;
}

/* ------------------------------------------------------------------ options -- */

typedef struct {
    int sorry;
    int blame;
    int debug;
    int rehearse;
    int dry_run;
    int detect_cycles;
    int trace;
    const char *input;
    const char *input_file;
    const char *ledger;
    const char *outbox;
    const char *source_name;
    const char *fixture_in; /* --rehearse only: these two must agree */
    const char *fixture_out;
    int has_steps;
    uint64_t steps;
    uint64_t limit;
} Options;

static int parse_count(const char *text, uint64_t *out) {
    uint64_t value = 0;
    if (*text == '\0') {
        return 0;
    }
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
        uint64_t digit = (uint64_t)(*p - '0');
        if (value > (UINT64_MAX - digit) / 10) {
            return 0;
        }
        value = value * 10 + digit;
    }
    *out = value;
    return 1;
}

static int usage_error(const char *message, const char *detail) {
    fprintf(stderr, "regret: %s%s%s\n", message, detail == NULL ? "" : ": ", detail == NULL ? "" : detail);
    return STATUS_USAGE;
}

/* No option takes another option as its value: `--ledger --dry-run` is a mistake. */
static int is_known_option(const char *text) {
    static const char *const known[] = {
        "--dry-run", "--sorry",      "--outbox",     "--ledger",    "--trace",       "--detect-cycles",
        "--steps",   "--limit",      "--input",      "--input-file", "-o",           "--keep-ir",
        "-O0",       "-O2",          "--shapes",     "--help",      "-h",            "--version",
        "--force",   "--blame",      "--debug",      "--rehearse",  "--source-name", "--fixture-in",
        "--fixture-out",
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(text, known[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int parse_options(int argc, char **argv, Options *o) {
    memset(o, 0, sizeof(*o));
    o->limit = DEFAULT_LIMIT;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--sorry") == 0) {
            o->sorry = 1;
        } else if (strcmp(a, "--blame") == 0) {
            o->blame = 1;
        } else if (strcmp(a, "--debug") == 0) {
            o->debug = 1;
        } else if (strcmp(a, "--rehearse") == 0) {
            o->rehearse = 1;
        } else if (strcmp(a, "--dry-run") == 0) {
            o->dry_run = 1;
        } else if (strcmp(a, "--detect-cycles") == 0) {
            o->detect_cycles = 1;
        } else if (strcmp(a, "--trace") == 0) {
            o->trace = 1;
        } else {
            const char **text = strcmp(a, "--input") == 0         ? &o->input
                                : strcmp(a, "--input-file") == 0  ? &o->input_file
                                : strcmp(a, "--ledger") == 0      ? &o->ledger
                                : strcmp(a, "--outbox") == 0      ? &o->outbox
                                : strcmp(a, "--source-name") == 0 ? &o->source_name
                                : strcmp(a, "--fixture-in") == 0  ? &o->fixture_in
                                : strcmp(a, "--fixture-out") == 0 ? &o->fixture_out
                                                                  : NULL;
            int steps = strcmp(a, "--steps") == 0;
            int limit = strcmp(a, "--limit") == 0;
            if (text == NULL && !steps && !limit) {
                return usage_error("unknown option", a);
            }
            if (i + 1 >= argc || is_known_option(argv[i + 1])) {
                return usage_error("this option needs a value", a);
            }
            const char *value = argv[++i];
            if (text != NULL) {
                *text = value;
            } else if (!parse_count(value, steps ? &o->steps : &o->limit)) {
                return usage_error("not a step count", value);
            } else if (steps) {
                o->has_steps = 1;
            }
        }
    }
    if (o->blame + o->debug + o->rehearse > 1) {
        return usage_error("choose one of --blame, --debug and --rehearse", NULL);
    }
    if (o->sorry && (o->debug || o->rehearse)) {
        return usage_error("--sorry does not combine with --debug or --rehearse", NULL);
    }
    if ((o->fixture_in == NULL) != (o->fixture_out == NULL) || (o->fixture_in != NULL && !o->rehearse)) {
        return usage_error("--fixture-in and --fixture-out go together, with --rehearse", NULL);
    }
    if (o->input != NULL && o->input_file != NULL) {
        return usage_error("give --input or --input-file, not both", NULL);
    }
    if (o->debug && o->input != NULL && strcmp(o->input, "-") == 0) {
        return usage_error("the debugger reads commands from stdin, so --input - is refused", NULL);
    }
    if (o->debug && (o->trace || o->detect_cycles || o->has_steps)) {
        return usage_error("--trace, --steps and --detect-cycles do not apply to --debug", NULL);
    }
    if (o->blame && (o->trace || o->detect_cycles || o->ledger != NULL || o->outbox != NULL)) {
        return usage_error("--trace, --detect-cycles, --ledger and --outbox do not apply to --blame", NULL);
    }
    if (o->rehearse && (o->trace || o->has_steps || o->ledger != NULL || o->outbox != NULL)) {
        return usage_error("--trace, --steps, --ledger and --outbox do not apply to --rehearse", NULL);
    }
    return STATUS_OK;
}

/* -------------------------------------------------------------------- input -- */

static int read_stream(FILE *file, Buffer *out) {
    char chunk[65536];
    size_t n;
    if (!buffer_put(out, "", 0)) {
        return 0;
    }
    while ((n = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        if (!buffer_put(out, chunk, n)) {
            return 0;
        }
    }
    return !ferror(file);
}

static int only_whitespace(const Buffer *b) {
    for (size_t i = 0; i < b->len; i++) {
        char c = b->data[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            return 0;
        }
    }
    return 1;
}

/* Parses the term in the file `path`, which must outlive the run. */
static int parse_file(const char *path, Term **out) {
    Buffer text = {NULL, 0, 0};
    FILE *file = fopen(path, "rb");
    int status = file != NULL && read_stream(file, &text) ? STATUS_OK : usage_error("cannot read", path);
    if (file != NULL) {
        fclose(file);
    }
    if (status == STATUS_OK) {
        status = parse_term(path, text.data, text.len, out);
    }
    buffer_free(&text);
    return status;
}

/* What was given explicitly or through a pipe; sets *found if anything was. */
static int given_input(const Options *o, Term **out, int *found) {
    *found = 0;
    if (o->input != NULL && strcmp(o->input, "-") != 0) {
        *found = 1;
        return parse_term("<input>", o->input, strlen(o->input), out);
    }
    if (o->input_file != NULL) {
        *found = 1;
        return parse_file(o->input_file, out);
    }
    Buffer text = {NULL, 0, 0};
    int status = STATUS_OK;
    int asked = o->input != NULL;
    if (!o->debug && (asked || !isatty(STDIN_FILENO))) {
        if (!read_stream(stdin, &text)) {
            status = usage_error("cannot read standard input", NULL);
        } else if (!only_whitespace(&text)) {
            *found = 1;
        } else if (asked) {
            status = usage_error("--input - was given, but standard input is empty", NULL);
        }
    }
    if (status == STATUS_OK && *found) {
        status = parse_term("<stdin>", text.data, text.len, out);
    }
    buffer_free(&text);
    return status;
}

/* ---------------------------------------------------------------- stepping -- */

static int32_t step(Term **slot, int backward, int commit) {
    return backward ? regret_step_bwd(slot, commit) : regret_step_fwd(slot, commit);
}

typedef struct {
    Options options;
    Term *current;
    int live; /* world rules really happen */
    char *ledger_path;
    int status;
} Run;

static void report_out_of_memory(void) {
    fprintf(stderr, "regret: out of memory. Nothing was half done.\n");
}

static void print_location(FILE *file, const RegretRule *rule) {
    if (rule->line == 0) {
        fprintf(file, "<world>:0");
    } else {
        fprintf(file, "%s:%u", source_label, rule->line);
    }
}

/* ------------------------------------------------- the outside world (§4) -- */

/*
 * Room for any record about `request`, taken before the first write so that
 * running out of memory can never come between a delivery and its record.
 */
static int prepare_line(Buffer *line, const char *request) {
    char *data = reserve_items(line->data, &line->capacity, strlen(request) + 32, 1);
    if (data == NULL) {
        return 0;
    }
    line->data = data;
    return 1;
}

typedef enum {
    APPEND_OK,
    APPEND_WRITE_ERR, /* the record is not whole in the ledger */
    APPEND_FSYNC_ERR  /* it was written whole and may or may not survive */
} Append;

static Append append_line(int fd, Buffer *line, const char *kind, const char *request) {
    line->len = 0;
    int ok = buffer_put(line, kind, strlen(kind)) && buffer_put(line, "(", 1) &&
             buffer_put(line, request, strlen(request)) && buffer_put(line, ")\n", 2);
    size_t done = 0;
    while (ok && done < line->len) {
        ssize_t n = write(fd, line->data + done, line->len - done);
        if (n > 0) {
            done += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            ok = 0;
        }
    }
    if (!ok) {
        return APPEND_WRITE_ERR;
    }
    return fsync(fd) == 0 ? APPEND_OK : APPEND_FSYNC_ERR;
}

static void report_unsynced(const char *path, const char *kind, const char *request) {
    fprintf(stderr,
            "regret: %s(%s) was written to %s but could not be synced.\n"
            "        The record may have reached disk. Reconcile the ledger by hand.\n",
            kind, request, path);
}

/* Keeps a descriptor of ours off stdin, stdout and stderr, even if one was closed. */
static int above_stdio(int fd) {
    if (fd < 0 || fd > STDERR_FILENO) {
        return fd;
    }
    int moved = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    int saved = errno;
    close(fd);
    errno = saved;
    return moved;
}

/* Opens and locks the ledger and reads all of it. Returns the fd or -1. */
static int open_ledger(const char *path, int create, Buffer *contents) {
    int fd = above_stdio(open(path, O_RDWR | O_APPEND | O_CLOEXEC | (create ? O_CREAT : 0), 0644));
    if (fd < 0) {
        fprintf(stderr, "regret: cannot open the ledger %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "regret: the ledger %s is in use by another process.\n", path);
        close(fd);
        return -1;
    }
    char chunk[65536];
    int ok = buffer_put(contents, "", 0);
    while (ok) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n > 0) {
            ok = buffer_put(contents, chunk, (size_t)n);
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            ok = 0;
        }
    }
    if (!ok) {
        fprintf(stderr, "regret: cannot read the ledger %s.\n", path);
    } else if (contents->len > 0 && contents->data[contents->len - 1] != '\n') {
        fprintf(stderr, "regret: the ledger %s ends in a half-written line; settle it by hand first.\n", path);
        ok = 0;
    }
    if (!ok) {
        close(fd);
        return -1;
    }
    return fd;
}

typedef struct {
    const char *request;
    size_t len;
    int delta;
} Entry;

static int compare_entries(const void *a, const void *b) {
    const Entry *x = a;
    const Entry *y = b;
    size_t common = x->len < y->len ? x->len : y->len;
    int order = memcmp(x->request, y->request, common);
    if (order != 0) {
        return order;
    }
    return x->len < y->len ? -1 : x->len > y->len;
}

/* Calls back with the request of every `kind(request)` line. */
static int line_record(const char *line, size_t len, const char *kind, Entry *out) {
    size_t head = strlen(kind);
    if (len < head + 2 || memcmp(line, kind, head) != 0 || line[head] != '(' || line[len - 1] != ')') {
        return 0;
    }
    out->request = line + head + 1;
    out->len = len - head - 2;
    return 1;
}

/*
 * 1 if some request was attempted more often than it was settled, 0 if none,
 * -1 if memory ran out. *open_request receives a copy of one such request.
 */
static int unresolved_attempt(const Buffer *ledger, Buffer *open_request) {
    Entry *entries = NULL;
    size_t len = 0;
    size_t capacity = 0;
    int result = 0;
    size_t start = 0;
    for (size_t i = 0; i < ledger->len; i++) {
        if (ledger->data[i] != '\n') {
            continue;
        }
        const char *line = ledger->data + start;
        size_t width = i - start;
        Entry entry = {NULL, 0, 0};
        if (line_record(line, width, "attempting", &entry)) {
            entry.delta = 1;
        } else if (line_record(line, width, "did", &entry) || line_record(line, width, "failed", &entry)) {
            entry.delta = -1;
        }
        start = i + 1;
        if (entry.delta == 0) {
            continue;
        }
        Entry *grown = reserve_items(entries, &capacity, len + 1, sizeof(Entry));
        if (grown == NULL) {
            free(entries);
            return -1;
        }
        entries = grown;
        entries[len++] = entry;
    }
    if (len > 1) {
        qsort(entries, len, sizeof(Entry), compare_entries);
    }
    long long balance = 0;
    for (size_t i = 0; i < len; i++) {
        balance += entries[i].delta;
        if (i + 1 == len || compare_entries(&entries[i], &entries[i + 1]) != 0) {
            if (balance > 0) {
                result = buffer_put(open_request, entries[i].request, entries[i].len) ? 1 : -1;
                break;
            }
            balance = 0;
        }
    }
    free(entries);
    return result;
}

static uint64_t count_records(const Buffer *ledger, const char *kind, const char *request) {
    uint64_t count = 0;
    size_t wanted = strlen(request);
    size_t start = 0;
    for (size_t i = 0; i < ledger->len; i++) {
        if (ledger->data[i] != '\n') {
            continue;
        }
        Entry entry;
        if (line_record(ledger->data + start, i - start, kind, &entry) && entry.len == wanted &&
            memcmp(entry.request, request, wanted) == 0) {
            count++;
        }
        start = i + 1;
    }
    return count;
}

typedef enum {
    DELIVERED,
    DELIVERY_FAILED,    /* definitely not sent */
    DELIVERY_UNKNOWN,   /* the outbox was killed or could not be waited for */
    DELIVERY_TIMED_OUT, /* we killed it */
    DELIVERY_SHORT      /* it claimed success without taking the whole request */
} Delivery;

static uint64_t outbox_timeout_ms = DEFAULT_OUTBOX_TIMEOUT_MS;

static uint64_t now_ms(void) {
    struct timespec now = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* Milliseconds left of the outbox deadline that began at `start`. */
static uint64_t time_left(uint64_t start) {
    uint64_t spent = now_ms() - start;
    return spent >= outbox_timeout_ms ? 0 : outbox_timeout_ms - spent;
}

/*
 * The program execvp would choose for `command`, found here so that it can be
 * run with execve: execvp hands a file with no `#!` to /bin/sh. The caller
 * frees the result; on NULL, errno says why.
 */
static char *find_program(const char *command) {
    Buffer path = {NULL, 0, 0};
    if (strchr(command, '/') != NULL) {
        return buffer_put(&path, command, strlen(command)) ? path.data : NULL;
    }
    const char *search = getenv("PATH");
    if (search == NULL) {
        search = "/usr/bin:/bin";
    }
    int denied = 0;
    while (*command != '\0') {
        size_t width = strcspn(search, ":");
        path.len = 0;
        int ok = width == 0 ? buffer_put(&path, ".", 1) : buffer_put(&path, search, width);
        if (!ok || !buffer_put(&path, "/", 1) || !buffer_put(&path, command, strlen(command))) {
            buffer_free(&path);
            errno = ENOMEM;
            return NULL;
        }
        struct stat found;
        if (stat(path.data, &found) == 0 && S_ISREG(found.st_mode)) {
            if (access(path.data, X_OK) == 0) {
                return path.data;
            }
            denied = 1;
        }
        if (search[width] == '\0') {
            break;
        }
        search += width + 1;
    }
    buffer_free(&path);
    errno = denied ? EACCES : ENOENT;
    return NULL;
}

/*
 * Writes all of `bytes` to the non-blocking pipe `fd`. Returns 1 when done, 0 if
 * the reader went away or the write failed, -1 if the deadline passed.
 */
static int send_bytes(int fd, const char *bytes, size_t len, uint64_t start) {
    size_t done = 0;
    while (done < len) {
        uint64_t left = time_left(start);
        if (left == 0) {
            return -1;
        }
        ssize_t n = write(fd, bytes + done, len - done);
        if (n > 0) {
            done += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd ready = {fd, POLLOUT, 0};
            if (poll(&ready, 1, left > INT_MAX ? INT_MAX : (int)left) < 0 && errno != EINTR) {
                return 0;
            }
        } else if (n >= 0 || errno != EINTR) {
            return 0;
        }
    }
    return 1;
}

/* Runs `command` with no shell and hands it the request on stdin. */
static Delivery deliver(const char *command, const char *request) {
    char *program = find_program(command);
    if (program == NULL) {
        fprintf(stderr, "regret: cannot run the outbox %s: %s\n", command, strerror(errno));
        return DELIVERY_FAILED;
    }
    int ends[2];
    if (pipe(ends) != 0) {
        free(program);
        return DELIVERY_FAILED;
    }
    ends[0] = above_stdio(ends[0]);
    ends[1] = above_stdio(ends[1]);
    pid_t child = -1;
    if (ends[0] >= 0 && ends[1] >= 0 && fcntl(ends[1], F_SETFL, O_NONBLOCK) == 0) {
        fflush(NULL);
        child = fork();
    }
    if (child < 0) {
        close(ends[0]);
        close(ends[1]);
        free(program);
        return DELIVERY_FAILED;
    }
    if (child == 0) {
        signal(SIGPIPE, SIG_DFL);
        close(ends[1]);
        dup2(ends[0], STDIN_FILENO);
        close(ends[0]);
        /* Our stdout carries the term; keep the outbox out of it. */
        if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
            int nowhere = open("/dev/null", O_WRONLY);
            dup2(nowhere, STDOUT_FILENO);
        }
        char *const arguments[] = {(char *)command, NULL};
        execve(program, arguments, environ);
        fprintf(stderr, "regret: cannot run the outbox %s: %s\n", command, strerror(errno));
        _exit(127);
    }
    close(ends[0]);
    free(program);

    uint64_t start = now_ms();
    int sent = send_bytes(ends[1], request, strlen(request), start);
    if (sent == 1) {
        sent = send_bytes(ends[1], "\n", 1, start);
    }
    if (close(ends[1]) != 0 && sent == 1) {
        sent = 0;
    }

    int status = 0;
    int timed_out = sent < 0;
    uint64_t nap = 1;
    while (!timed_out) {
        pid_t reaped = waitpid(child, &status, WNOHANG);
        if (reaped == child) {
            break;
        }
        if (reaped < 0 && errno != EINTR) {
            return DELIVERY_UNKNOWN;
        }
        uint64_t left = time_left(start);
        if (left == 0) {
            timed_out = 1;
        } else {
            poll(NULL, 0, (int)(nap < left ? nap : left));
            nap = nap < 32 ? nap * 2 : nap;
        }
    }
    if (timed_out) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        return DELIVERY_TIMED_OUT;
    }
    if (!WIFEXITED(status)) {
        return DELIVERY_UNKNOWN;
    }
    if (WEXITSTATUS(status) != 0) {
        return DELIVERY_FAILED;
    }
    return sent == 1 ? DELIVERED : DELIVERY_SHORT;
}

static int request_text(const Term *term, Buffer *out) {
    Sink sink = {NULL, out, 0};
    return term_write(&sink, term);
}

/*
 * Forward over the world rule: check, reserve, record the attempt, deliver,
 * record the outcome, and only then rewrite (which can no longer fail).
 */
static int world_forward(Run *run) {
    Buffer request = {NULL, 0, 0};
    Buffer ledger = {NULL, 0, 0};
    Buffer unsettled = {NULL, 0, 0};
    Buffer line = {NULL, 0, 0};
    int fd = -1;
    int result = -1;
    run->status = STATUS_WORLD;
    /* The probe matched outside(request, diary, then). */
    if (!request_text(run->current->child[0], &request)) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        goto done;
    }
    fd = open_ledger(run->ledger_path, 1, &ledger);
    if (fd < 0) {
        goto done;
    }
    int open = unresolved_attempt(&ledger, &unsettled);
    if (open < 0) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        goto done;
    }
    if (open > 0) {
        fprintf(stderr,
                "regret: %s records attempting(%s) with no outcome.\n"
                "        It may or may not have happened. Settle it before doing anything else.\n",
                run->ledger_path, unsettled.data);
        goto done;
    }
    if (!prepare_line(&line, request.data) || !rt_reserve(2, 2)) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        goto done;
    }
    Append recorded = append_line(fd, &line, "attempting", request.data);
    if (recorded == APPEND_WRITE_ERR) {
        fprintf(stderr, "regret: cannot write to the ledger %s; nothing was sent.\n", run->ledger_path);
        goto done;
    }
    if (recorded == APPEND_FSYNC_ERR) {
        fprintf(stderr, "regret: nothing was sent.\n");
        report_unsynced(run->ledger_path, "attempting", request.data);
        goto done;
    }
    Delivery outcome = DELIVERED;
    if (run->options.outbox != NULL) {
        outcome = deliver(run->options.outbox, request.data);
    } else if (fprintf(stderr, "regret: delivering %s (no --outbox; this notice is the delivery).\n",
                       request.data) < 0 ||
               fflush(stderr) != 0) {
        outcome = DELIVERY_FAILED;
    }
    switch (outcome) {
    case DELIVERED:
        break;
    case DELIVERY_FAILED:
        recorded = append_line(fd, &line, "failed", request.data);
        if (recorded == APPEND_WRITE_ERR) {
            fprintf(stderr, "regret: delivery of %s failed, and the ledger could not record it.\n", request.data);
        } else {
            fprintf(stderr, "regret: delivery of %s failed. Nothing was sent.\n", request.data);
            if (recorded == APPEND_FSYNC_ERR) {
                report_unsynced(run->ledger_path, "failed", request.data);
            }
        }
        goto done;
    case DELIVERY_UNKNOWN:
        fprintf(stderr, "regret: the outbox did not finish. %s may or may not have been sent.\n", request.data);
        goto done;
    case DELIVERY_TIMED_OUT:
        fprintf(stderr,
                "regret: the outbox did not finish within %llu ms and was killed.\n"
                "        %s may or may not have been sent.\n",
                (unsigned long long)outbox_timeout_ms, request.data);
        goto done;
    case DELIVERY_SHORT:
        fprintf(stderr,
                "regret: the outbox reported success without taking the whole request.\n"
                "        %s may or may not have been sent.\n",
                request.data);
        goto done;
    }
    recorded = append_line(fd, &line, "did", request.data);
    if (recorded == APPEND_WRITE_ERR) {
        fprintf(stderr, "regret: %s was sent, but the ledger could not record it.\n", request.data);
        goto done;
    }
    if (recorded == APPEND_FSYNC_ERR) {
        fprintf(stderr, "regret: %s was sent.\n", request.data);
        report_unsynced(run->ledger_path, "did", request.data);
        goto done;
    }
    if (regret_step_fwd(&run->current, 1) > 0) {
        run->status = STATUS_OK;
        result = 1;
    }
done:
    rt_release_reserved();
    if (fd >= 0) {
        close(fd);
    }
    buffer_free(&request);
    buffer_free(&ledger);
    buffer_free(&unsettled);
    buffer_free(&line);
    return result;
}

/* Backward over the world rule: the term is restored; the world gets a note. */
static int world_backward(Run *run) {
    Buffer request = {NULL, 0, 0};
    Buffer ledger = {NULL, 0, 0};
    Buffer line = {NULL, 0, 0};
    int fd = -1;
    int result = -1;
    run->status = STATUS_WORLD;
    /* The probe matched inside(then, did(request, diary)). */
    if (!request_text(run->current->child[1]->child[0], &request)) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        goto done;
    }
    if (access(run->ledger_path, F_OK) == 0 || errno != ENOENT) {
        fd = open_ledger(run->ledger_path, 0, &ledger);
        if (fd < 0) {
            goto done;
        }
    }
    if (fd < 0 ||
        count_records(&ledger, "did", request.data) <= count_records(&ledger, "apology", request.data)) {
        fprintf(stderr,
                "regret: %s does not show that %s was ever sent and not yet apologised for.\n"
                "        I will not apologise for something I cannot prove I did.\n",
                run->ledger_path, request.data);
        goto done;
    }
    if (!prepare_line(&line, request.data) || !rt_reserve(3, 1)) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        goto done;
    }
    Append recorded = append_line(fd, &line, "apology", request.data);
    if (recorded == APPEND_WRITE_ERR) {
        fprintf(stderr, "regret: cannot write to the ledger %s; no apology was recorded.\n", run->ledger_path);
        goto done;
    }
    if (recorded == APPEND_FSYNC_ERR) {
        report_unsynced(run->ledger_path, "apology", request.data);
        goto done;
    }
    fprintf(stderr,
            "regret: I cannot un-send %s.\n"
            "        I have written an apology in %s instead.\n",
            request.data, run->ledger_path);
    if (regret_step_bwd(&run->current, 1) > 0) {
        run->status = STATUS_OK;
        result = 1;
    }
done:
    rt_release_reserved();
    if (fd >= 0) {
        close(fd);
    }
    buffer_free(&request);
    buffer_free(&ledger);
    buffer_free(&line);
    return result;
}

/*
 * Takes one step. Returns 1 if the term moved (*rule is the rule used), 0 if no
 * rule applies, or -1 with run->status set and the term unchanged.
 */
static int move_once(Run *run, int backward, int32_t *rule) {
    int32_t id = step(&run->current, backward, 0);
    if (rule != NULL) {
        *rule = id;
    }
    if (id <= 0) {
        return 0;
    }
    if (run->live && regret_rules[id - 1].effect_kind == REGRET_WORLD_EFFECT) {
        return backward ? world_backward(run) : world_forward(run);
    }
    if (step(&run->current, backward, 1) < 0) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        return -1;
    }
    return 1;
}

/* The path of the ledger: --ledger, or ./<stem>.evidence. */
static char *ledger_path_for(const Options *o) {
    const char *chosen = o->ledger;
    Buffer path = {NULL, 0, 0};
    if (chosen != NULL) {
        return buffer_put(&path, chosen, strlen(chosen)) ? path.data : NULL;
    }
    const char *slash = strrchr(regret_source_name, '/');
    const char *base = slash == NULL ? regret_source_name : slash + 1;
    size_t len = strlen(base);
    if (len > 5 && strcmp(base + len - 5, ".oops") == 0) {
        len -= 5;
    }
    if (buffer_put(&path, "./", 2) && buffer_put(&path, base, len) && buffer_put(&path, ".evidence", 9)) {
        return path.data;
    }
    buffer_free(&path);
    return NULL;
}

/* ------------------------------------------------------------------- modes -- */

/* Sets *cycled once the term is back to its starting point. */
static int check_cycle(Run *run, const Term *start, int *cycled) {
    int equal = term_equal(run->current, start);
    if (equal < 0) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        return 0;
    }
    *cycled = equal;
    return 1;
}

static Term *remember_start(Run *run) {
    Term *start = term_clone(run->current);
    if (start == NULL) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
    }
    return start;
}

/* run and --sorry: move until a normal form, --steps, a cycle or the limit. */
static void execute(Run *run) {
    const Options *o = &run->options;
    int backward = o->sorry;
    Term *start = NULL;
    uint64_t taken = 0;
    if (o->detect_cycles && (start = remember_start(run)) == NULL) {
        return;
    }
    if (o->trace) {
        print_line(stderr, run->current);
    }
    for (;;) {
        if (o->has_steps && taken == o->steps) {
            break;
        }
        if (taken == o->limit) {
            if (step(&run->current, backward, 0) != 0) {
                fprintf(stderr, "regret: stopped at the step limit (%llu); there is more to do.\n",
                        (unsigned long long)o->limit);
                run->status = STATUS_LIMIT;
            } else if (o->has_steps) {
                fprintf(stderr, "regret: only %llu of %llu steps were possible.\n", (unsigned long long)taken,
                        (unsigned long long)o->steps);
                run->status = STATUS_LIMIT;
            }
            break;
        }
        int32_t rule = 0;
        int moved = move_once(run, backward, &rule);
        if (moved < 0) {
            break;
        }
        if (moved == 0) {
            if (o->has_steps) {
                fprintf(stderr, "regret: only %llu of %llu steps were possible.\n", (unsigned long long)taken,
                        (unsigned long long)o->steps);
                run->status = STATUS_LIMIT;
            }
            break;
        }
        taken++;
        if (o->trace) {
            print_line(stderr, run->current);
        }
        if (start != NULL) {
            int cycled = 0;
            if (!check_cycle(run, start, &cycled)) {
                break;
            }
            if (cycled) {
                fprintf(stderr, "regret: a cycle. After %llu steps you are back where you started.\n",
                        (unsigned long long)taken);
                run->status = STATUS_LIMIT;
                break;
            }
        }
    }
    rt_destroy(start);
    if (run->status == STATUS_OK && !print_line(stdout, run->current)) {
        run->status = STATUS_FAULT;
    }
}

/* Every step backward from here, and who is responsible for it. */
static void blame(Run *run) {
    const Options *o = &run->options;
    uint64_t taken = 0;
    for (;;) {
        print_line(stdout, run->current);
        int32_t id = step(&run->current, 1, 0);
        if (id == 0) {
            puts(taken == 0 ? "You have nobody to blame." : "  because of you.");
            break;
        }
        if (o->has_steps && taken == o->steps) {
            break;
        }
        if (taken == o->limit) {
            fprintf(stderr, "regret: stopped at the step limit (%llu); the blame goes further.\n",
                    (unsigned long long)o->limit);
            run->status = STATUS_LIMIT;
            break;
        }
        printf("  because of ");
        print_location(stdout, &regret_rules[id - 1]);
        printf("   %s\n", regret_rules[id - 1].text);
        if (ferror(stdout)) {
            break;
        }
        if (move_once(run, 1, NULL) < 0) {
            break;
        }
        taken++;
    }
}

/*
 * The .in fixture, run forward without effects, must arrive at the .out fixture.
 * On a cycle there is no ending, so passing through it is enough.
 */
static void check_fixtures(Run *run) {
    const Options *o = &run->options;
    Term *expected = NULL;
    Term *start = NULL;
    uint64_t taken = 0;
    int met = 0;
    int cycled = 0;
    rt_destroy(run->current);
    run->current = NULL;
    run->status = parse_file(o->fixture_in, &run->current);
    if (run->status == STATUS_OK) {
        run->status = parse_file(o->fixture_out, &expected);
    }
    if (run->status == STATUS_OK) {
        start = remember_start(run);
    }
    while (start != NULL) {
        int equal = term_equal(run->current, expected);
        if (equal < 0) {
            report_out_of_memory();
            run->status = STATUS_FAULT;
            break;
        }
        int more = step(&run->current, 0, 0) != 0;
        met = more ? met || equal : equal;
        if (more && !cycled && taken == o->limit) {
            printf("  Fixtures: not checked; %s reaches no ending within %llu steps\n", o->fixture_in,
                   (unsigned long long)o->limit);
            break;
        }
        if (!more || cycled) {
            if (met) {
                printf("  Fixtures: consistent (%s runs to %s)\n", o->fixture_in, o->fixture_out);
            } else {
                printf("  Fixtures: mismatch. %s does not run to %s, which says:\n    ", o->fixture_in,
                       o->fixture_out);
                print_line(stdout, expected);
                printf("  but the run %s:\n    ", more ? "goes in a circle without it, through" : "ends at");
                print_line(stdout, run->current);
                run->status = STATUS_INPUT;
            }
            break;
        }
        if (move_once(run, 0, NULL) <= 0) {
            break;
        }
        taken++;
        if (!check_cycle(run, start, &cycled)) {
            break;
        }
    }
    rt_destroy(start);
    rt_destroy(expected);
}

/* Forward without effects, back the same distance, and compare. */
static void rehearse(Run *run) {
    uint64_t forward = 0;
    uint64_t backward = 0;
    int cycled = 0;
    int limited = 0;
    Term *start = remember_start(run);
    if (start == NULL) {
        return;
    }
    printf("rehearsal of %s\n  Beginning: ", source_label);
    print_line(stdout, start);
    while (!cycled) {
        if (forward == run->options.limit) {
            limited = step(&run->current, 0, 0) != 0;
            break;
        }
        int moved = move_once(run, 0, NULL);
        if (moved <= 0) {
            break;
        }
        forward++;
        if (!check_cycle(run, start, &cycled)) {
            break;
        }
    }
    if (run->status == STATUS_OK) {
        printf("  Steps forward: %llu\n", (unsigned long long)forward);
        printf("  %s: ", limited ? "Stopped at" : cycled ? "Came back to" : "Ending");
        print_line(stdout, run->current);
        while (backward < forward && move_once(run, 1, NULL) > 0) {
            backward++;
        }
    }
    if (run->status == STATUS_OK) {
        int equal = 0;
        if (check_cycle(run, start, &equal)) {
            int exact = equal && backward == forward;
            printf("  Steps backward: %llu\n", (unsigned long long)backward);
            printf("  Round trip: %s\n", exact ? "exact" : "mismatch");
            if (cycled) {
                printf("  Cycle: returns to the start after %llu steps\n", (unsigned long long)forward);
            } else if (limited) {
                printf("  Cycle: none found before the step limit\n");
            } else {
                printf("  Cycle: none\n");
            }
            if (!exact) {
                run->status = STATUS_FAULT;
            } else {
                if (run->options.fixture_in != NULL) {
                    check_fixtures(run);
                }
                if (run->status == STATUS_OK) {
                    puts("You can live with this decision.");
                    if (cycled || limited) {
                        run->status = STATUS_LIMIT;
                    }
                }
            }
        }
    }
    rt_destroy(start);
}

/* ----------------------------------------------------------------- debugger -- */

#define MAX_BREAKPOINTS 64

typedef struct {
    uint32_t lines[MAX_BREAKPOINTS];
    size_t len;
} Breakpoints;

static int breaks_at(const Breakpoints *b, uint32_t line) {
    for (size_t i = 0; i < b->len; i++) {
        if (b->lines[i] == line) {
            return 1;
        }
    }
    return 0;
}

/* Moves up to `wanted` steps, and no more than the step limit. */
static void walk(Run *run, int backward, uint64_t wanted) {
    for (uint64_t i = 0; i < wanted; i++) {
        if (i == run->options.limit && step(&run->current, backward, 0) != 0) {
            puts("Stopped at the step limit.");
            break;
        }
        int moved = move_once(run, backward, NULL);
        if (moved == 0) {
            puts(backward ? "This is the beginning. Nothing came before it."
                          : "This is an ending. Nothing comes after it.");
        }
        if (moved <= 0) {
            break;
        }
    }
    print_line(stdout, run->current);
}

static void resume(Run *run, const Breakpoints *breakpoints) {
    uint64_t taken = 0;
    for (;;) {
        int32_t id = step(&run->current, 0, 0);
        if (id == 0) {
            puts("This is an ending. Nothing comes after it.");
            break;
        }
        const RegretRule *rule = &regret_rules[id - 1];
        if (taken > 0 && rule->line != 0 && breaks_at(breakpoints, rule->line)) {
            printf("breakpoint before ");
            print_location(stdout, rule);
            printf("   %s\n", rule->text);
            break;
        }
        if (taken == run->options.limit) {
            puts("Stopped at the step limit.");
            break;
        }
        if (move_once(run, 0, NULL) <= 0) {
            break;
        }
        taken++;
    }
    print_line(stdout, run->current);
}

/*
 * Walks back to the beginning and then forward again the same distance. No copy
 * and no history: the laws are enough to get back. Returns 0 if stranded.
 */
static int debug_blame(Run *run) {
    uint64_t taken = 0;
    int ok = 1;
    for (;;) {
        print_line(stdout, run->current);
        int32_t id = step(&run->current, 1, 0);
        if (id == 0) {
            puts(taken == 0 ? "You have nobody to blame." : "  because of you.");
            break;
        }
        if (taken == run->options.limit) {
            puts("  ... and further than the step limit.");
            break;
        }
        printf("  because of ");
        print_location(stdout, &regret_rules[id - 1]);
        printf("   %s\n", regret_rules[id - 1].text);
        if (step(&run->current, 1, 1) < 0) {
            report_out_of_memory();
            run->status = STATUS_FAULT;
            break;
        }
        taken++;
    }
    while (ok && taken > 0) {
        ok = step(&run->current, 0, 1) > 0;
        taken--;
    }
    return ok;
}

/* Shows one neighbouring term without doing anything to the world. */
static int peek(Run *run, int backward) {
    const char *name = backward ? "previous" : "next";
    int32_t id = step(&run->current, backward, 0);
    if (id == 0) {
        printf("%s: nothing\n", name);
        return 1;
    }
    if (step(&run->current, backward, 1) < 0) {
        report_out_of_memory();
        run->status = STATUS_FAULT;
        return 1;
    }
    printf("%s: ", name);
    print_line(stdout, run->current);
    printf("  by ");
    print_location(stdout, &regret_rules[id - 1]);
    printf("   %s\n", regret_rules[id - 1].text);
    return step(&run->current, !backward, 1) > 0;
}

static const char *const HELP =
    "step [N]    (n, s)  go forward\n"
    "sorry [N]   (b)     go backward\n"
    "continue    (c)     go forward to an ending or a breakpoint\n"
    "rewind      (r)     go back to the beginning\n"
    "print       (p)     show the current term\n"
    "blame               show how you got here\n"
    "peek                show the neighbouring terms without moving\n"
    "break LINE          stop before the rule on LINE\n"
    "delete LINE         remove that breakpoint\n"
    "help, quit  (q)\n";

static void debug(Run *run) {
    Breakpoints breakpoints = {{0}, 0};
    char line[256];
    int interactive = isatty(STDIN_FILENO);
    int failure = STATUS_OK; /* of the last move that failed; quitting keeps it */
    print_line(stdout, run->current);
    for (;;) {
        fflush(stdout);
        if (interactive) {
            fputs("(regret) ", stderr);
        }
        if (fgets(line, sizeof(line), stdin) == NULL) {
            break;
        }
        if (strchr(line, '\n') == NULL && !feof(stdin)) {
            int c;
            while ((c = getchar()) != EOF && c != '\n') {
            }
            puts("That line is too long.");
            continue;
        }
        char command[32] = "";
        char argument[32] = "";
        char extra[2] = "";
        int fields = sscanf(line, "%31s %31s %1s", command, argument, extra);
        if (fields < 1) {
            continue;
        }
        uint64_t count = 1;
        if (fields > 2 || (fields == 2 && !parse_count(argument, &count))) {
            puts("Expected a command and at most one number. Try help.");
            continue;
        }
        run->status = STATUS_OK;
        int stranded = 0;
        if (!strcmp(command, "step") || !strcmp(command, "n") || !strcmp(command, "s")) {
            walk(run, 0, count);
        } else if (!strcmp(command, "sorry") || !strcmp(command, "b")) {
            walk(run, 1, count);
        } else if (!strcmp(command, "continue") || !strcmp(command, "c")) {
            resume(run, &breakpoints);
        } else if (!strcmp(command, "rewind") || !strcmp(command, "r")) {
            walk(run, 1, UINT64_MAX);
        } else if (!strcmp(command, "print") || !strcmp(command, "p")) {
            print_line(stdout, run->current);
        } else if (!strcmp(command, "blame")) {
            stranded = !debug_blame(run);
        } else if (!strcmp(command, "peek")) {
            stranded = !peek(run, 0) || !peek(run, 1);
        } else if (!strcmp(command, "break") || !strcmp(command, "delete")) {
            int adding = command[0] == 'b';
            uint32_t at = 0;
            for (uint32_t i = 0; fields == 2 && i < regret_rule_count; i++) {
                if (regret_rules[i].line != 0 && regret_rules[i].line == count) {
                    at = regret_rules[i].line;
                }
            }
            if (at == 0) {
                puts("No rule starts on that line.");
            } else if (adding && !breaks_at(&breakpoints, at) && breakpoints.len < MAX_BREAKPOINTS) {
                breakpoints.lines[breakpoints.len++] = at;
                printf("breakpoint on line %u\n", at);
            } else if (!adding) {
                for (size_t i = 0; i < breakpoints.len; i++) {
                    if (breakpoints.lines[i] == at) {
                        breakpoints.lines[i] = breakpoints.lines[--breakpoints.len];
                        printf("deleted the breakpoint on line %u\n", at);
                        break;
                    }
                }
            }
        } else if (!strcmp(command, "help")) {
            fputs(HELP, stdout);
        } else if (!strcmp(command, "quit") || !strcmp(command, "q")) {
            break;
        } else {
            puts("Unknown command. Try help.");
        }
        if (stranded) {
            report_out_of_memory();
            run->status = STATUS_FAULT;
            return;
        }
        if (run->status != STATUS_OK) {
            failure = run->status;
        }
    }
    run->status = failure;
}

/* --------------------------------------------------------------------- main -- */

/* With no ending to hand, find the one the default beginning leads to. */
static int run_to_ending(Run *run) {
    Term *start = remember_start(run);
    if (start == NULL) {
        return run->status;
    }
    uint64_t taken = 0;
    int cycled = 0;
    for (;;) {
        if (taken == run->options.limit && step(&run->current, 0, 0) != 0) {
            fprintf(stderr, "regret: the default beginning reaches no ending within the step limit.\n");
            run->status = STATUS_LIMIT;
            break;
        }
        int32_t moved = regret_step_fwd(&run->current, 1); /* dry: never touches the world */
        if (moved < 0) {
            report_out_of_memory();
            run->status = STATUS_FAULT;
        }
        if (moved <= 0) {
            break;
        }
        taken++;
        if (!check_cycle(run, start, &cycled)) {
            break;
        }
        if (cycled) {
            fprintf(stderr, "regret: the default beginning is on a cycle, so there is no ending. Use --input.\n");
            run->status = STATUS_LIMIT;
            break;
        }
    }
    rt_destroy(start);
    return run->status;
}

/* Chooses the starting term (SPEC.md §5.4). */
static int resolve_input(Run *run) {
    const Options *o = &run->options;
    int found = 0;
    int status = given_input(o, &run->current, &found);
    if (status != STATUS_OK || found) {
        return status;
    }
    int backward = o->sorry || o->blame;
    if (backward && regret_default_bwd != NULL) {
        return parse_term("<default output>", regret_default_bwd, strlen(regret_default_bwd), &run->current);
    }
    if (regret_default_fwd == NULL) {
        return usage_error("this program has no default term; give one with --input", NULL);
    }
    status = parse_term("<default input>", regret_default_fwd, strlen(regret_default_fwd), &run->current);
    if (status == STATUS_OK && backward) {
        status = run_to_ending(run);
    }
    return status;
}

static int has_world_rule(void) {
    for (uint32_t i = 0; i < regret_rule_count; i++) {
        if (regret_rules[i].effect_kind == REGRET_WORLD_EFFECT) {
            return 1;
        }
    }
    return 0;
}

static int start_run(Run *run) {
    const Options *o = &run->options;
    int dry = o->dry_run || o->blame || o->rehearse || (o->debug && o->ledger == NULL);
    run->live = has_world_rule() && !dry;
    if (run->live && o->detect_cycles) {
        return usage_error("--detect-cycles is not available when effects are live; add --dry-run", NULL);
    }
    if (run->live) {
        run->ledger_path = ledger_path_for(o);
        if (run->ledger_path == NULL) {
            report_out_of_memory();
            return STATUS_FAULT;
        }
    }
    if (!load_static_symbols()) {
        report_out_of_memory();
        return STATUS_FAULT;
    }
    int status = resolve_input(run);
    if (status != STATUS_OK) {
        return status;
    }
    if (o->debug) {
        debug(run);
    } else if (o->blame) {
        blame(run);
    } else if (o->rehearse) {
        rehearse(run);
    } else {
        execute(run);
    }
    return run->status;
}

int32_t rt_main(int32_t argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL); /* an ignored SIGCHLD would lose the outbox's status */
    const char *setting = getenv("REGRET_AUDIT");
    int auditing = setting != NULL && strcmp(setting, "1") == 0;
    uint64_t number = 0;
    setting = getenv("REGRET_FAIL_ALLOC_AT");
    if (setting != NULL && parse_count(setting, &number)) {
        fail_alloc_at = number;
    }
    setting = getenv("REGRET_MAX_DEPTH");
    if (setting != NULL && parse_count(setting, &number) && number > 0 && number <= UINT32_MAX) {
        max_depth = (uint32_t)number;
    }
    setting = getenv("REGRET_OUTBOX_TIMEOUT_MS");
    if (setting != NULL && parse_count(setting, &number) && number > 0) {
        outbox_timeout_ms = number;
    }

    Run run;
    memset(&run, 0, sizeof(run));
    int status = parse_options(argc, argv, &run.options);
    if (status == STATUS_OK) {
        source_label = run.options.source_name != NULL ? run.options.source_name : regret_source_name;
        status = start_run(&run);
    }
    if ((fflush(stdout) != 0 || ferror(stdout)) && status == STATUS_OK) {
        fprintf(stderr, "regret: could not write the result.\n");
        status = STATUS_FAULT;
    }
    /* A rehearsal that stops at a limit has already come all the way back. */
    int stranded = status == STATUS_WORLD || status == STATUS_FAULT || (status == STATUS_LIMIT && !run.options.rehearse);
    if (run.current != NULL && stranded) {
        fprintf(stderr, "regret: you are here:\n");
        print_line(stderr, run.current);
    }

    rt_destroy(run.current);
    rt_release_reserved();
    free(run.ledger_path);
    free_symbols();
    if (auditing) {
        fprintf(stderr, "regret: audit: total_allocs=%llu total_frees=%llu live_nodes=%llu peak_live_nodes=%llu\n",
                (unsigned long long)audit.total_allocs, (unsigned long long)audit.total_frees,
                (unsigned long long)audit.live_nodes, (unsigned long long)audit.peak_live_nodes);
        if (audit.live_nodes != 0) {
            fprintf(stderr, "regret: audit: LEAK: %llu node(s) were never freed.\n",
                    (unsigned long long)audit.live_nodes);
            status = STATUS_FAULT;
        }
    }
    return status;
}
