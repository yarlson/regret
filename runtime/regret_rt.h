/*
 * REGRET runtime ABI (SPEC.md sections 4 and 5).
 *
 * A compiled program is one LLVM object that exports the metadata and the two
 * step functions below, linked with libregret_rt.a. Terms are trees: every node
 * has exactly one owner. There is no GC, no refcount and no history.
 */
#ifndef REGRET_RT_H
#define REGRET_RT_H

#include <stddef.h>
#include <stdint.h>

typedef struct Term {
    uint32_t sym;         /* 1-based SymbolId (0 invalid) */
    uint32_t arity;       /* 0..255 */
    struct Term *child[]; /* offset 8 */
} Term;

typedef struct {
    const char *name;
    uint32_t arity;
    uint32_t first_line; /* 0 for the host world rule */
    uint32_t first_col;
} RegretSymbol;

typedef struct {
    const char *text; /* canonical rule text */
    uint32_t line;
    uint32_t col;
    uint32_t effect_kind; /* 0 = pure, 1 = world boundary */
} RegretRule;

_Static_assert(sizeof(void *) == 8, "REGRET needs 64-bit pointers");
_Static_assert(sizeof(Term) == 8, "Term header is 8 bytes");
_Static_assert(offsetof(Term, sym) == 0, "Term.sym at offset 0");
_Static_assert(offsetof(Term, arity) == 4, "Term.arity at offset 4");
_Static_assert(offsetof(Term, child) == 8, "Term.child at offset 8");
_Static_assert(sizeof(RegretSymbol) == 24, "RegretSymbol is 24 bytes");
_Static_assert(sizeof(RegretRule) == 24, "RegretRule is 24 bytes");

#define REGRET_PURE_EFFECT 0u
#define REGRET_WORLD_EFFECT 1u

/* Exported by the compiled program. */
extern const char *const regret_source_name;
extern const RegretSymbol regret_symbols[];
extern const uint32_t regret_symbol_count;
extern const RegretRule regret_rules[];
extern const uint32_t regret_rule_count;
extern const char *const regret_default_fwd; /* NULL if none */
extern const char *const regret_default_bwd; /* NULL if none */

/*
 * Returns 0 if no rule matches, the 1-based rule id if one does, or -1 if a
 * shell could not be allocated (the term is then untouched). With commit == 0
 * nothing is allocated or written.
 */
extern int32_t regret_step_fwd(Term **slot, int32_t commit);
extern int32_t regret_step_bwd(Term **slot, int32_t commit);

/* Allocates one shell, taking a reserved one of the same arity first. */
Term *rt_alloc(uint32_t sym, uint32_t arity);
void rt_free_shell(Term *t);

/* Sets aside `count` shells of `arity`. Returns 1, or 0 with nothing reserved. */
int rt_reserve(uint32_t arity, uint32_t count);
void rt_release_reserved(void);

/* Iterative, allocation-free; accepts NULL and partially built terms. */
void rt_destroy(Term *t);

int32_t rt_main(int32_t argc, char **argv);

#endif
