#!/usr/bin/env bash
# End-to-end checks of the LLVM backend, the C runtime and the driver.
# Needs `make all` first, and LLVM 23 (clang, llvm-as, opt, llc) on PATH.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1
REGRET="$ROOT/build/regret"
T=$(mktemp -d "${TMPDIR:-/tmp}/regret-e2e.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
# A non-terminal stdin is read as the input term, so never inherit the caller's.
exec </dev/null

export REGRET_AUDIT=1
export ASAN_OPTIONS=detect_leaks=1
export UBSAN_OPTIONS=halt_on_error=1
unset REGRET_MAX_DEPTH

PASSED=0
FAILED=0
pass() { PASSED=$((PASSED + 1)); }
fail() { FAILED=$((FAILED + 1)); printf 'FAIL: %s\n' "$1"; }
eq() { if [ "$2" = "$3" ]; then pass; else fail "$1: expected [$2], got [$3]"; fi; }
has() { case "$3" in *"$2"*) pass ;; *) fail "$1: [$2] not in [$3]" ;; esac; }
lacks() { case "$3" in *"$2"*) fail "$1: [$2] unexpectedly in [$3]" ;; *) pass ;; esac; }
# same LABEL EXPECTED_FILE ACTUAL_FILE: byte for byte.
same() { if diff -u "$2" "$3" >"$T/diff"; then pass; else fail "$1"; cat "$T/diff"; fi; }

# run NAME CMD...: sets OUT, ERR and RC; any sanitizer report or leak fails.
run() {
    local label=$1
    shift
    "$@" >"$T/out" 2>"$T/err" </dev/null
    RC=$?
    OUT=$(cat "$T/out")
    ERR=$(cat "$T/err")
    case "$ERR" in
        *Sanitizer* | *"runtime error:"* | *LEAK*) fail "$label: sanitizer or audit report: $ERR" ;;
    esac
}

SHOWCASES="hello bool heist shredder_good rle serialize migrate transfer breakup friday_deploy"

echo "== IR verifies, assembles and compiles at -O0 and -O2"
for name in $SHOWCASES; do
    "$REGRET" emit-ir "examples/$name.oops" -o "$T/$name.ll" || fail "$name emit-ir"
    llvm-as "$T/$name.ll" -o "$T/$name.bc" || fail "$name llvm-as"
    opt -passes=verify "$T/$name.bc" -o "$T/$name.ok.bc" || fail "$name verify"
    llc -relocation-model=pic -filetype=obj "$T/$name.ok.bc" -o "$T/$name.o" || fail "$name llc"
    "$REGRET" build "examples/$name.oops" -o "$T/$name.O2" || fail "$name build -O2"
    "$REGRET" build "examples/$name.oops" -o "$T/$name.O0" -O0 || fail "$name build -O0"
    [ -x "$T/$name.O2" ] && [ -x "$T/$name.O0" ] && pass || fail "$name binaries"
done

echo "== sanitized binaries (ASan + UBSan, step functions instrumented)"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -g -O1 -Wno-override-module"
# shellcheck disable=SC2086
clang -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror $SAN -c runtime/regret_rt.c -o "$T/rt.san.o" || exit 1
sanitized() { # source.oops output
    "$REGRET" emit-ir "$1" -o "$2.ll" || return 1
    # ASan only instruments IR functions that ask for it.
    sed 's/^\(define i32 @regret_step_[a-z]*(ptr %slot, i32 %commit)\) {$/\1 sanitize_address {/' "$2.ll" >"$2.san.ll"
    # shellcheck disable=SC2086
    clang $SAN "$2.san.ll" "$T/rt.san.o" -o "$2"
}
for name in $SHOWCASES; do
    sanitized "examples/$name.oops" "$T/$name" || fail "$name sanitized build"
done
clang -fsanitize=address -S -emit-llvm "$T/heist.san.ll" -o "$T/heist.asan.ll" 2>/dev/null
has "step functions carry ASan checks" "__asan_report" "$(cat "$T/heist.asan.ll")"

# trip NAME INPUT ENDING: forward to ENDING, backward to INPUT.
trip() {
    local bin=$T/$1
    run "$1 forward" "$bin" --input "$2"
    eq "$1 forward status" 0 "$RC"
    eq "$1 ending" "$3" "$OUT"
    run "$1 backward" "$bin" --sorry --input "$3"
    eq "$1 backward status" 0 "$RC"
    eq "$1 beginning" "$2" "$OUT"
    has "$1 audit" "live_nodes=0" "$ERR"
    run "$1 rehearsal" "$bin" --rehearse --input "$2"
    eq "$1 rehearsal status" 0 "$RC"
    has "$1 rehearsal exact" "Round trip: exact" "$OUT"
}

echo "== every showcase round-trips"
trip hello silence 'hello(world)'
trip bool 'not(true)' 'false'
trip bool 'not(false)' 'true'
trip shredder_good 'shred("dear diary")' 'confetti("dear diary")'
trip rle 'encode(a(a(a(b(b(end))))))' 'encoded(bs(more(one), as(more(more(one)), done)))'
trip serialize 'save(node(leaf(1), node(leaf(2), leaf(3))))' 'saved(lit(3, lit(2, fork(lit(1, fork(eof))))))'
trip migrate 'migrate(row(v1(1, ada, lovelace), row(v1(2, alan, turing), end)))' \
    'migrated(row(v2(1, name(lovelace, ada)), row(v2(2, name(turing, alan)), end)))'
trip transfer 'transfer(coin(coin(zero)), coin(coin(coin(zero))), zero)' \
    'committed(coin(coin(zero)), coin(zero), coin(coin(zero)))'
trip transfer 'transfer(coin(coin(zero)), coin(zero), zero)' 'declined(coin(zero), coin(zero), coin(zero))'

echo "== heist vaults of 0..10 in both directions"
pile() { # count direction
    local out=empty i
    if [ "$2" = vault ]; then
        for ((i = $1 - 1; i >= 0; i--)); do out="item(loot$i, $out)"; done
    else
        for ((i = 0; i < $1; i++)); do out="item(loot$i, $out)"; done
    fi
    printf '%s' "$out"
}
for count in 0 1 2 3 4 5 6 7 8 9 10; do
    trip heist "enter($(pile $count vault))" "flee($(pile $count bag))"
done

echo "== depth: a million by default, 100,000 items on a 256 KiB stack"
vault_file() { # count file
    awk -v n="$1" 'BEGIN {
        printf "enter("; for (i = 0; i < n; i++) printf "item(x%d, ", i
        printf "empty"; for (i = 0; i <= n; i++) printf ")"; printf "\n" }' >"$2"
}
vault_file 10000 "$T/vault10k"
REGRET_MAX_DEPTH=4096 run "a low limit refuses deep input" "$T/heist" --input-file "$T/vault10k"
eq "low depth limit status" 3 "$RC"
has "low depth limit message" "nests too deeply" "$ERR"
vault_file 999999 "$T/vault1m"
run "a million levels are accepted" "$T/heist.O2" --steps 0 --input-file "$T/vault1m"
eq "a million levels status" 0 "$RC"
vault_file 1000000 "$T/vault1m1"
run "one level more is refused" "$T/heist.O2" --steps 0 --input-file "$T/vault1m1"
eq "one level more status" 3 "$RC"
has "one level more message" "nests too deeply" "$ERR"
run "10k forward" "$T/heist" --input-file "$T/vault10k"
eq "10k forward status" 0 "$RC"
printf '%s\n' "$OUT" >"$T/bag10k"
run "10k backward" "$T/heist" --sorry --input-file "$T/bag10k"
eq "10k backward status" 0 "$RC"
eq "10k restored" "$(cat "$T/vault10k")" "$OUT"
vault_file 100000 "$T/vault100k"
(ulimit -s 256 && "$T/heist.O2" --input-file "$T/vault100k" 2>/dev/null |
    "$T/heist.O2" --sorry --detect-cycles 2>"$T/err100k" >"$T/back100k")
eq "100k on a small stack" 0 $?
cmp -s "$T/vault100k" "$T/back100k" && pass || fail "100k restored"
has "100k audit" "live_nodes=0" "$(cat "$T/err100k")"
# The pipe from the README: no environment variable needed.
"$REGRET" examples/heist.oops <"$T/vault10k" 2>/dev/null |
    "$REGRET" --sorry examples/heist.oops >"$T/back10k" 2>/dev/null
eq "10k through the driver" "0 0" "${PIPESTATUS[*]}"
same "10k restored through the driver" "$T/vault10k" "$T/back10k"

echo "== allocation failure is atomic at every allocation"
printf 'start($x) <-> a($x)\na($x) <-> b(c, d($x), e)\nb(c, d($x), e) <-> f($x, $x2, g) \n' >/dev/null
printf 'start($x) <-> a($x)\na($x) <-> b(c, d($x), e)\nb(c, d($x), e) <-> f(g(h($x)), i, j)\n' >"$T/grow.oops"
sanitized "$T/grow.oops" "$T/grow" || fail "grow sanitized build"
printf 'start($x) <-> wide(c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, $x)\n' >"$T/wide.oops"
sanitized "$T/wide.oops" "$T/wide" || fail "wide sanitized build"
eq "wide: one chained cleanup per allocation after the first" 12 \
    "$(sed -n '/@regret_step_fwd/,/^}/p' "$T/wide.ll" | grep -c 'br label %oom\.r1\.')"
# Twelve chained frees and the matched shell of start going forward.
eq "wide: cleanup is linear" 13 "$(sed -n '/@regret_step_fwd/,/^}/p' "$T/wide.ll" | grep -c 'call void @rt_free_shell')"
for program in grow heist wide; do
    if [ "$program" = heist ]; then input='enter(item(a, item(b, empty)))'; else input='start(seed)'; fi
    for direction in forward backward; do
        if [ "$direction" = backward ]; then
            run "$program ending" "$T/$program" --input "$input"
            input=$OUT
            flag=--sorry
        else
            flag=--trace
        fi
        run "$program states" "$T/$program" $flag --trace --input "$input"
        states=$ERR
        total=$(sed -n 's/.*total_allocs=\([0-9]*\).*/\1/p' "$T/err")
        for ((n = 1; n <= total; n++)); do
            REGRET_FAIL_ALLOC_AT=$n run "$program $direction OOM $n" "$T/$program" $flag --input "$input"
            eq "$program $direction OOM $n status" 8 "$RC"
            eq "$program $direction OOM $n prints no result" "" "$OUT"
            has "$program $direction OOM $n leaks nothing" "live_nodes=0" "$ERR"
            here=$(sed -n '/you are here:/{n;p;}' "$T/err")
            if [ -n "$here" ]; then
                case "
$states
" in *"
$here
"*) pass ;; *) fail "$program $direction OOM $n: half-done state $here" ;; esac
            fi
        done
    done
done

echo "== steps, limits, cycles"
run "zero steps" "$T/heist" --steps 0 --input 'enter(empty)'
eq "zero steps status" 0 "$RC"
eq "zero steps term" 'enter(empty)' "$OUT"
run "exact steps" "$T/heist" --steps 2 --input 'enter(empty)'
eq "exact steps status" 0 "$RC"
eq "exact steps term" 'flee(empty)' "$OUT"
run "too many steps" "$T/heist" --steps 3 --input 'enter(empty)'
eq "too many steps status" 4 "$RC"
has "too many steps keeps state" 'flee(empty)' "$ERR"
run "limit exactly enough" "$T/heist" --limit 2 --input 'enter(empty)'
eq "limit exactly enough status" 0 "$RC"
run "limit too small" "$T/heist" --limit 1 --input 'enter(empty)'
eq "limit too small status" 4 "$RC"
has "limit keeps state" 'rob(empty, empty)' "$ERR"
printf 'a <-> b\nb <-> a\n' >"$T/cycle.oops"
sanitized "$T/cycle.oops" "$T/cycle" || fail "cycle sanitized build"
run "cycle" "$T/cycle" --detect-cycles --input a
eq "cycle status" 4 "$RC"
has "cycle message" "After 2 steps you are back" "$ERR"
run "no default" "$T/cycle"
eq "no default status" 2 "$RC"
run "cycle without detection" "$T/cycle" --limit 7 --input a
eq "cycle limit status" 4 "$RC"
run "cycle rehearsal" "$T/cycle" --rehearse --input a
eq "cycle rehearsal status" 4 "$RC"
has "cycle rehearsal exact" "Round trip: exact" "$OUT"
has "cycle rehearsal status line" "Cycle: returns to the start after 2 steps" "$OUT"
lacks "a finished rehearsal is not stranded" "you are here" "$ERR"

echo "== input resolution"
printf 'enter(item(piped, empty))' | "$T/heist" >"$T/out" 2>/dev/null
eq "piped stdin" 'flee(item(piped, empty))' "$(cat "$T/out")"
printf '  \n\t\n' | "$T/hello" >"$T/out" 2>/dev/null
eq "blank stdin falls back to the default" 'hello(world)' "$(cat "$T/out")"
printf 'silence' | "$T/hello" --input - >"$T/out" 2>/dev/null
eq "--input -" 'hello(world)' "$(cat "$T/out")"
printf 'enter(empty)' >"$T/term"
run "--input-file" "$T/heist" --input-file "$T/term"
eq "--input-file result" 'flee(empty)' "$OUT"
printf 'f($x) <-> g($x)\n' >"$T/fix.oops"
printf '# a fixture\nf(in)\n' >"$T/fix.in"
printf 'g("from out")\n' >"$T/fix.out"
sanitized "$T/fix.oops" "$T/fix" || fail "fixture build"
run "companion .in" "$T/fix"
eq "companion .in result" 'g(in)' "$OUT"
run "companion .out" "$T/fix" --sorry
eq "companion .out result" 'f("from out")' "$OUT"

echo "== canonical printing and invalid input"
run "quoting" "$T/shredder_good" --input 'shred("a \"b\" \\ \n\t né")'
eq "quoting result" 'confetti("a \"b\" \\ \n\t né")' "$OUT"
run "quoted identifiers print bare" "$T/shredder_good" --input ' shred ( "abc" ) # note'
eq "bare result" 'confetti(abc)' "$OUT"
bad() { # label input expected
    run "$1" "$T/heist" --input "$2"
    eq "$1 status" 3 "$RC"
    has "$1 message" "$3" "$ERR"
}
bad "variable" 'enter($x)' "no variables"
bad "empty arguments" 'enter(f())' "empty argument list"
bad "trailing comma" 'enter(f(a,))' "trailing comma"
bad "forgetting" 'enter(_)' "asking me to forget"
bad "arrow" 'enter(a) -> b' "how do we get back"
bad "assignment" '=' "Things only become"
bad "static arity" 'enter(a, b)' "previously had 1 argument (at examples/heist.oops:1:1)"
bad "dynamic arity" 'enter(item(f(a), f(a, b)))' "f previously had 1 argument (at <input>:1:12)"
bad "trailing term" 'enter(a) b' "something follows"
bad "quoted with arguments" 'enter("f"(a))' "takes no arguments"
many=$(awk 'BEGIN { printf "enter(f("; for (i = 0; i < 256; i++) printf "%sa%d", i ? "," : "", i; printf "))" }')
bad "arity over 255" "$many" "at most 255"
run "usage" "$T/heist" --loud
eq "unknown option status" 2 "$RC"
run "debug refuses stdin input" "$T/heist" --debug --input -
eq "debug --input - status" 2 "$RC"

echo "== blame and debugger"
run "blame at a beginning" "$T/heist" --blame --input 'enter(empty)'
has "nobody to blame" "You have nobody to blame." "$OUT"
run "blame" "$T/heist" --blame --input 'flee(empty)'
eq "blame status" 0 "$RC"
has "blame cites" "  because of examples/heist.oops:3   rob(empty, \$bag) <-> flee(\$bag)" "$OUT"
has "blame ends" "  because of you." "$OUT"
printf 'n 2\nb\npeek\nblame\nbreak 3\nc\nbreak 99\ndelete 3\nr\nc\nnonsense\nq\n' |
    "$T/heist" --debug --input 'enter(item(a, empty))' >"$T/out" 2>"$T/err"
eq "debug status" 0 $?
has "debug breakpoint" "breakpoint before examples/heist.oops:3" "$(cat "$T/out")"
has "debug unknown command" "Unknown command" "$(cat "$T/out")"
eq "debug ends at the ending" 'flee(item(a, empty))' "$(tail -n 2 "$T/out" | head -n 1)"
has "debug audit" "live_nodes=0" "$(cat "$T/err")"

echo "== the outside world"
world() { (cd "$T/world" && "$@"); }
fresh_world() { rm -rf "$T/world" && mkdir "$T/world"; }
REQUEST='email(ex, "i miss you")'
DRAFT='draft(ex, "i miss you")'
SENT="sent(did($REQUEST, nothing))"
ledger() { cat "$T/world/breakup.evidence" 2>/dev/null; }

fresh_world
run "dry run" world "$T/breakup" --dry-run --input "$DRAFT"
eq "dry run result" "$SENT" "$OUT"
run "blame is dry" world "$T/breakup" --blame --input "$SENT"
run "rehearsal is dry" world "$T/breakup" --rehearse --input "$DRAFT"
printf 'c\nr\nq\n' | (cd "$T/world" && "$T/breakup" --debug --input "$DRAFT" >/dev/null 2>&1)
eq "dry modes write no ledger" "" "$(ls "$T/world")"
run "cycles with live effects" world "$T/breakup" --detect-cycles --input "$DRAFT"
eq "cycles with live effects status" 2 "$RC"

run "send" world "$T/breakup" --input "$DRAFT"
eq "send status" 0 "$RC"
eq "send result" "$SENT" "$OUT"
eq "send ledger" "attempting($REQUEST)
did($REQUEST)" "$(ledger)"
run "sorry" world "$T/breakup" --sorry --input "$SENT"
eq "sorry status" 0 "$RC"
eq "sorry result" "$DRAFT" "$OUT"
has "sorry message" "regret: I cannot un-send $REQUEST.
        I have written an apology in ./breakup.evidence instead." "$ERR"
eq "sorry ledger" "attempting($REQUEST)
did($REQUEST)
apology($REQUEST)" "$(ledger)"
before=$(ledger)
run "second apology" world "$T/breakup" --sorry --input "$SENT"
eq "second apology status" 5 "$RC"
eq "second apology writes nothing" "$before" "$(ledger)"

run "forged" world "$T/breakup" --sorry --input 'sent(did(fake, nothing))'
eq "forged status" 5 "$RC"
eq "forged writes nothing" "$before" "$(ledger)"
has "forged keeps state" 'inside(sigh, did(fake, nothing))' "$ERR"
fresh_world
run "forged without a ledger" world "$T/breakup" --sorry --input 'sent(did(fake, nothing))'
eq "forged without a ledger status" 5 "$RC"
eq "no ledger is created" "" "$(ls "$T/world")"

# Both directions through the compiler driver and a pipe, sharing one ledger.
(cd "$T/world" && "$REGRET" "$ROOT/examples/breakup.oops" --input "$DRAFT" --ledger L 2>/dev/null |
    "$REGRET" --sorry "$ROOT/examples/breakup.oops" --ledger L >out 2>/dev/null)
eq "driver pipe status" 0 $?
eq "driver pipe restores" "$DRAFT" "$(cat "$T/world/out")"
eq "driver pipe ledger" 3 "$(wc -l <"$T/world/L" | tr -d ' ')"

# Outbox programs are executed directly, without a shell.
fresh_world
printf '#!/bin/sh\ncat >>"%s/world/mail"\n' "$T" >"$T/post"
printf '#!/bin/sh\nexit 1\n' >"$T/bounce"
printf '#!/bin/sh\nkill -KILL $$\n' >"$T/vanish"
chmod +x "$T/post" "$T/bounce" "$T/vanish"
run "outbox" world "$T/breakup" --input "$DRAFT" --outbox "$T/post"
eq "outbox status" 0 "$RC"
eq "outbox received the request" "$REQUEST" "$(cat "$T/world/mail")"
for outbox in "$T/bounce" "$T/missing"; do
    fresh_world
    run "failed outbox" world "$T/breakup" --input "$DRAFT" --outbox "$outbox"
    eq "failed outbox status" 5 "$RC"
    eq "failed outbox ledger" "attempting($REQUEST)
failed($REQUEST)" "$(ledger)"
    has "failed outbox keeps state" "outside($REQUEST, nothing, sigh)" "$ERR"
    run "retry after a definite failure" world "$T/breakup" --input "$DRAFT"
    eq "retry status" 0 "$RC"
done
fresh_world
run "outbox killed" world "$T/breakup" --input "$DRAFT" --outbox "$T/vanish"
eq "outbox killed status" 5 "$RC"
eq "outbox killed stays unresolved" "attempting($REQUEST)" "$(ledger)"
run "unresolved attempt blocks" world "$T/breakup" --input 'draft(other, hi)'
eq "unresolved attempt status" 5 "$RC"
eq "unresolved attempt writes nothing" "attempting($REQUEST)" "$(ledger)"
fresh_world
printf 'attempting(half' >"$T/world/breakup.evidence"
run "torn ledger" world "$T/breakup" --input "$DRAFT"
eq "torn ledger status" 5 "$RC"
eq "torn ledger untouched" 'attempting(half' "$(ledger)"
fresh_world
mkdir "$T/world/breakup.evidence"
run "unwritable ledger" world "$T/breakup" --input "$DRAFT"
eq "unwritable ledger status" 5 "$RC"

# With only a .in file, --sorry finds the ending by a dry run, then needs proof.
fresh_world
cp examples/breakup.oops "$T/world/breakup.oops"
printf '%s\n' "$DRAFT" >"$T/world/breakup.in"
run "fallback without proof" world "$REGRET" --sorry breakup.oops
eq "fallback without proof status" 5 "$RC"
eq "the dry fallback performs nothing" "breakup.in
breakup.oops" "$(ls "$T/world")"
run "fallback send" world "$REGRET" breakup.oops
run "fallback sorry" world "$REGRET" --sorry breakup.oops
eq "fallback sorry result" "$DRAFT" "$OUT"

echo "== out of memory never follows ledger or outbox writes"
# Fail every allocation in turn: the ledger must be either untouched or complete.
world_oom() { # direction input
    local n total
    fresh_world
    [ "$1" = --sorry ] && world "$T/breakup" --input "$DRAFT" >/dev/null 2>&1
    cp "$T/world/breakup.evidence" "$T/seed" 2>/dev/null || : >"$T/seed"
    run "count" world "$T/breakup" $1 --input "$2"
    total=$(sed -n 's/.*total_allocs=\([0-9]*\).*/\1/p' "$T/err")
    for ((n = 1; n <= total; n++)); do
        fresh_world
        cp "$T/seed" "$T/world/breakup.evidence"
        REGRET_FAIL_ALLOC_AT=$n run "world $1 OOM $n" world "$T/breakup" $1 --input "$2"
        eq "world $1 OOM $n status" 8 "$RC"
        has "world $1 OOM $n leaks nothing" "live_nodes=0" "$ERR"
        lines=$(ledger | grep -c .)
        attempts=$(ledger | grep -c '^attempting')
        dids=$(ledger | grep -c '^did')
        eq "world $1 OOM $n: no attempt without its outcome" "$attempts" "$dids"
        if [ "$1" = --sorry ] && [ "$lines" -gt 2 ]; then
            # Once the apology is written the world step must have completed.
            lacks "world $1 OOM $n: apologised yet stuck inside" "inside(sigh" "$ERR"
        fi
    done
}
world_oom --trace "$DRAFT"
world_oom --sorry "$SENT"

echo "== the driver"
run "driver run" "$REGRET" examples/heist.oops --input 'enter(empty)'
eq "driver run result" 'flee(empty)' "$OUT"
run "driver status" "$REGRET" run --steps 9 examples/hello.oops
eq "driver passes the status through" 4 "$RC"
"$REGRET" examples/heist.oops 2>/dev/null | "$REGRET" --sorry examples/heist.oops >"$T/out" 2>/dev/null
eq "driver pipe" 0 $?
has "driver pipe returns to enter" 'enter(item(' "$(cat "$T/out")"
printf 'enter(item(typed, empty))' | "$REGRET" examples/heist.oops >"$T/out" 2>/dev/null
eq "driver inherits stdin" 'flee(item(typed, empty))' "$(cat "$T/out")"
printf 'n\nq\n' | "$REGRET" debug examples/heist.oops >"$T/out" 2>/dev/null
eq "driver debug" 0 $?
has "driver debug steps" 'rob(' "$(cat "$T/out")"
mkdir "$T/fresh"
(cd "$T/fresh" && "$REGRET" build "$ROOT/examples/hello.oops" --keep-ir 2>"$T/err")
eq "build default output and --keep-ir status" 0 $?
[ -x "$T/fresh/hello" ] && [ -s "$T/fresh/hello.ll" ] && pass || fail "build default output and --keep-ir"
eq "the default build writes exactly these" "hello
hello.ll" "$(ls "$T/fresh")"
mkdir "$T/scratch"
TMPDIR="$T/scratch" "$REGRET" examples/hello.oops >/dev/null 2>&1 </dev/null
eq "temporary files are removed" "" "$(ls "$T/scratch")"

echo "== golden diagnostics, byte for byte"
for code in E001 E002 E003 E004 E005 E006 E007 E008 E009 E010; do
    run "$code" "$REGRET" check "tests/golden/$code.oops"
    eq "$code status" 1 "$RC"
    eq "$code says nothing on stdout" "" "$OUT"
    same "$code golden" "tests/golden/$code.txt" "$T/err"
done
run "the shredder itself" "$REGRET" check examples/shredder_bad.oops
sed 's#tests/golden/E001.oops#examples/shredder_bad.oops#' tests/golden/E001.txt >"$T/expected"
same "shredder_bad says E001 verbatim" "$T/expected" "$T/err"

echo "== therapy"
run "therapy refuses" "$REGRET" therapy examples/shredder_bad.oops
eq "therapy refusal status" 1 "$RC"
cat >"$T/expected" <<'EOF'
therapy for examples/shredder_bad.oops

error[E001] irreversible decision

  $document has disappeared.

  Where exactly do you expect me to
  get it from when we go backwards?

  Think about what you've done.

  at examples/shredder_bad.oops:2:7

Let us talk about it.

  examples/shredder_bad.oops:2:1
  You wrote:         shred($document) <-> confetti
  Have you tried:    shred($document) <-> confetti($document)
EOF
same "therapy prescription" "$T/expected" "$T/out"

run "therapy heist" "$REGRET" therapy examples/heist.oops
eq "therapy heist status" 0 "$RC"
cat >"$T/expected" <<'EOF'
therapy for examples/heist.oops

Rules: 3. Not one of them forgets anything.

shapes:
  enter(empty | item/2)
  rob(empty | item/2, empty | item/2)
  item(any, empty | item/2)
  flee(empty | item/2)
beginnings:
  examples/heist.oops:1:1  enter($vault)
endings:
  examples/heist.oops:3:1  flee($bag)

Rehearsing from examples/heist.in. A dry run: nothing is performed.
rehearsal of examples/heist.oops
  Beginning: enter(item(gold, item(cash, item(diamonds, empty))))
  Steps forward: 5
  Ending: flee(item(diamonds, item(cash, item(gold, empty))))
  Steps backward: 5
  Round trip: exact
  Cycle: none
  Fixtures: consistent (examples/heist.in runs to examples/heist.out)
You can live with this decision.
EOF
same "therapy heist report" "$T/expected" "$T/out"

for name in $SHOWCASES; do
    run "therapy $name" "$REGRET" therapy "examples/$name.oops"
    eq "therapy $name status" 0 "$RC"
    has "therapy $name exact" "Round trip: exact" "$OUT"
    eq "therapy $name conclusion" "You can live with this decision." "$(tail -n 1 "$T/out")"
done

printf 'a <-> b\nb <-> a\n' >"$T/loop.oops"
for flag in "" --detect-cycles; do
    # shellcheck disable=SC2086
    run "therapy cycle $flag" "$REGRET" therapy $flag "$T/loop.oops"
    eq "therapy cycle status" 0 "$RC"
    has "therapy cycle beginning" "Rehearsing from a left side, there being no beginning." "$OUT"
    has "therapy cycle steps" "Steps forward: 2" "$OUT"
    has "therapy cycle back" "Steps backward: 2" "$OUT"
    has "therapy cycle found" "Cycle: returns to the start after 2 steps" "$OUT"
    eq "therapy cycle conclusion" "You can live with this decision." "$(tail -n 1 "$T/out")"
    eq "therapy cycle is quiet on stderr" "" "$(grep -v '^regret: audit:' "$T/err")"
done

run "therapy --input --limit" "$REGRET" therapy examples/heist.oops --input 'enter(item(x, empty))' --limit 1
eq "therapy limit status" 0 "$RC"
has "therapy uses the given term" "Beginning: enter(item(x, empty))" "$OUT"
has "therapy stops at the limit" "Stopped at: rob(item(x, empty), empty)" "$OUT"
has "therapy limit round trip" "Round trip: exact" "$OUT"
has "therapy fixtures unverifiable within the limit" "Fixtures: not checked" "$OUT"
printf 'enter(empty)' >"$T/term"
run "therapy --input-file" "$REGRET" therapy examples/heist.oops --input-file "$T/term"
has "therapy input file" "Beginning: enter(empty)" "$OUT"
printf 'enter(item(piped, empty))' | "$REGRET" therapy examples/heist.oops >"$T/out" 2>/dev/null
has "therapy leaves stdin alone" "Beginning: enter(item(gold," "$(cat "$T/out")"
printf 'enter(item(piped, empty))' | "$REGRET" therapy examples/heist.oops --input - >"$T/out" 2>/dev/null
has "therapy --input - reads stdin" "Beginning: enter(item(piped, empty))" "$(cat "$T/out")"
run "therapy bad option" "$REGRET" therapy --steps 1 examples/heist.oops
eq "therapy bad option status" 2 "$RC"
run "therapy bad input" "$REGRET" therapy examples/heist.oops --input 'enter($x)'
eq "therapy bad input status" 3 "$RC"
lacks "no conclusion without a rehearsal" "You can live" "$OUT"

# Fixtures that disagree are reported, and nothing is concluded.
cp examples/heist.oops examples/heist.in "$T/"
printf 'flee(item(gold, empty))\n' >"$T/heist.out"
run "therapy bad fixtures" "$REGRET" therapy "$T/heist.oops"
eq "therapy bad fixtures status" 3 "$RC"
has "therapy names the mismatch" "Fixtures: mismatch." "$OUT"
has "therapy shows the real ending" "flee(item(diamonds, item(cash, item(gold, empty))))" "$OUT"
lacks "bad fixtures are not lived with" "You can live" "$OUT"
run "therapy bad fixtures with --input" "$REGRET" therapy "$T/heist.oops" --input 'enter(empty)'
eq "fixtures are checked whatever the input" 3 "$RC"
rm "$T/heist.out"
run "therapy one fixture" "$REGRET" therapy "$T/heist.oops"
eq "therapy one fixture status" 0 "$RC"
lacks "one fixture is nothing to compare" "Fixtures:" "$OUT"

# The fixture check under the sanitizers, and with every allocation failing.
run "sanitized fixtures" "$T/heist" --rehearse --input-file examples/heist.in \
    --fixture-in examples/heist.in --fixture-out examples/heist.out
eq "sanitized fixtures status" 0 "$RC"
has "sanitized fixtures audit" "live_nodes=0" "$ERR"
total=$(sed -n 's/.*total_allocs=\([0-9]*\).*/\1/p' "$T/err")
[ "${total:-0}" -gt 0 ] && pass || fail "the fixture rehearsal allocates something"
for ((n = 1; n <= total; n++)); do
    REGRET_FAIL_ALLOC_AT=$n run "fixtures OOM $n" "$T/heist" --rehearse --input-file examples/heist.in \
        --fixture-in examples/heist.in --fixture-out examples/heist.out
    eq "fixtures OOM $n status" 8 "$RC"
    has "fixtures OOM $n leaks nothing" "live_nodes=0" "$ERR"
    lacks "fixtures OOM $n concludes nothing" "You can live" "$OUT"
done
run "half a fixture pair" "$T/heist" --rehearse --fixture-in examples/heist.in
eq "half a fixture pair status" 2 "$RC"

fresh_world
(cd "$T/world" && "$REGRET" therapy "$ROOT/examples/breakup.oops" >out 2>/dev/null)
eq "therapy breakup status" 0 $?
eq "therapy performs nothing" "out" "$(ls "$T/world")"
mkdir "$T/scratch2"
TMPDIR="$T/scratch2" "$REGRET" therapy examples/hello.oops >/dev/null 2>&1
eq "therapy removes its temporary files" "" "$(ls "$T/scratch2")"

echo "== the showcased defaults"
for name in heist migrate; do
    "$REGRET" "examples/$name.oops" >"$T/$name.end" 2>/dev/null
    eq "$name default forward status" 0 $?
    "$REGRET" --sorry "examples/$name.oops" >"$T/$name.begin" 2>/dev/null
    eq "$name default backward status" 0 $?
    "$REGRET" "examples/$name.oops" 2>/dev/null |
        "$REGRET" --sorry "examples/$name.oops" >"$T/$name.again" 2>/dev/null
    same "$name pipe returns where it began" "$T/$name.begin" "$T/$name.again"
done
same "heist.out is canonical" examples/heist.out "$T/heist.end"
same "heist.in is canonical" examples/heist.in "$T/heist.begin"
eq "migrate ends in the new schema" \
    'migrated(row(v2(1, name(lovelace, ada)), row(v2(2, name(turing, alan)), row(v2(3, name(hopper, grace)), end))))' \
    "$(cat "$T/migrate.end")"
eq "migrate rolls back to the old schema" \
    'migrate(row(v1(1, ada, lovelace), row(v1(2, alan, turing), row(v1(3, grace, hopper), end))))' \
    "$(cat "$T/migrate.begin")"

echo "== blame through the driver"
run "driver blame" "$REGRET" blame examples/heist.oops
eq "driver blame status" 0 "$RC"
eq "blame ends with you" "  because of you." "$(tail -n 1 "$T/out")"
run "driver blame at a beginning" "$REGRET" blame examples/heist.oops --input 'enter(empty)'
eq "blame at a beginning status" 0 "$RC"
printf 'enter(empty)\nYou have nobody to blame.\n' >"$T/expected"
same "nobody to blame, exactly" "$T/expected" "$T/out"

echo "== debugger, there and back"
START='enter(item(a, item(b, empty)))'
printf 'step\nstep 2\npeek\nblame\nsorry\nsorry 2\nsorry\nstep 4\nrewind\nquit\n' |
    "$REGRET" debug examples/heist.oops --input "$START" >"$T/out" 2>/dev/null
eq "debug session status" 0 $?
cat >"$T/expected" <<'EOF'
enter(item(a, item(b, empty)))
rob(item(a, item(b, empty)), empty)
rob(empty, item(b, item(a, empty)))
next: flee(item(b, item(a, empty)))
  by examples/heist.oops:3   rob(empty, $bag) <-> flee($bag)
previous: rob(item(b, empty), item(a, empty))
  by examples/heist.oops:2   rob(item($x, $xs), $bag) <-> rob($xs, item($x, $bag))
rob(empty, item(b, item(a, empty)))
  because of examples/heist.oops:2   rob(item($x, $xs), $bag) <-> rob($xs, item($x, $bag))
rob(item(b, empty), item(a, empty))
  because of examples/heist.oops:2   rob(item($x, $xs), $bag) <-> rob($xs, item($x, $bag))
rob(item(a, item(b, empty)), empty)
  because of examples/heist.oops:1   enter($vault) <-> rob($vault, empty)
enter(item(a, item(b, empty)))
  because of you.
rob(item(b, empty), item(a, empty))
enter(item(a, item(b, empty)))
This is the beginning. Nothing came before it.
enter(item(a, item(b, empty)))
flee(item(b, item(a, empty)))
This is the beginning. Nothing came before it.
enter(item(a, item(b, empty)))
EOF
same "debug transcript" "$T/expected" "$T/out"
eq "rewind recovers the starting term" "$START" "$(tail -n 1 "$T/out")"

echo "== forgetting"
mkdir "$T/keep"
cp examples/heist.oops "$T/keep/heist.oops"
printf 'did(something)\n' >"$T/keep/heist.evidence"
(cd "$T/keep" && "$REGRET" forget --force >out 2>../forget.err)
eq "forget --force status" 7 $?
eq "forget deletes nothing" "heist.evidence
heist.oops
out" "$(ls "$T/keep")"
eq "forget leaves the evidence" 'did(something)' "$(cat "$T/keep/heist.evidence")"
same "forget leaves the program" examples/heist.oops "$T/keep/heist.oops"
has "forget explains" "forget is permanently disabled." "$(cat "$T/forget.err")"

echo "== no output destroys a program"
P=$T/protect
mkdir "$P"
cp examples/heist.oops "$P/a.oops"
cp examples/heist.oops "$P/source"
# refused LABEL COMMAND...: status 2 and the program as it was.
refused() {
    local label=$1
    shift
    (cd "$P" && "$REGRET" "$@" >/dev/null 2>"$T/err")
    eq "$label status" 2 $?
    same "$label leaves the program" examples/heist.oops "$P/a.oops"
    same "$label leaves the source" examples/heist.oops "$P/source"
}
ln -s a.oops "$P/symlink"
ln "$P/a.oops" "$P/hardlink"
ln -s source "$P/sneaky.ll"
ln -s unwritten.oops "$P/dangling"
for command in build emit-ir; do
    for out in a.oops ./a.oops "$P/a.oops" symlink hardlink dangling other.oops A.OOPS; do
        refused "$command -o $out" "$command" ./a.oops -o "$out"
    done
    refused "$command onto a source not named .oops" "$command" source -o ./source
done
refused "--keep-ir through a symlink" build source -o sneaky --keep-ir
# Only a case-insensitive file system makes SOURCE the same file as source.
if [ -e "$P/SOURCE" ]; then
    refused "emit-ir onto the source in other case" emit-ir source -o SOURCE
    refused "build onto the source in other case" build source -o SOURCE
fi
[ ! -e "$P/unwritten.oops" ] && [ ! -e "$P/other.oops" ] && pass || fail "no program is created"

echo "== an option is never a value"
printf '#!/bin/sh\ncat >>"%s/world/mail"\n' "$T" >"$T/post"
chmod +x "$T/post"
fresh_world
run "--ledger --dry-run" world "$T/breakup" --input "$DRAFT" --ledger --dry-run --outbox "$T/post"
eq "--ledger --dry-run status" 2 "$RC"
run "--ledger --dry-run through the driver" world "$REGRET" "$ROOT/examples/breakup.oops" \
    --input "$DRAFT" --ledger --dry-run --outbox "$T/post"
eq "--ledger --dry-run through the driver status" 2 "$RC"
eq "--ledger --dry-run does nothing at all" "" "$(ls "$T/world")"
for option in --input --input-file --ledger --outbox --steps --limit; do
    for value in --dry-run --sorry --outbox --ledger --trace --detect-cycles --steps --limit --input \
        --input-file -o --keep-ir -O0 -O2 --shapes --help --version; do
        run "$option $value" "$T/hello" "$option" "$value"
        eq "$option $value status" 2 "$RC"
    done
done

echo "== options a mode has no use for"
for flags in "--debug --trace" "--debug --steps 1" "--debug --detect-cycles" "--blame --trace" \
    "--blame --detect-cycles" "--blame --ledger L" "--blame --outbox post" "--rehearse --trace"; do
    # shellcheck disable=SC2086
    run "$flags" "$T/heist" $flags --input 'enter(empty)'
    eq "$flags status" 2 "$RC"
done

echo "== blame --steps"
run "blame --steps 1" "$REGRET" blame --steps 1 examples/heist.oops
eq "blame --steps 1 status" 0 "$RC"
eq "blame --steps 1 takes one step" \
    'flee(item(diamonds, item(cash, item(gold, empty))))
  because of examples/heist.oops:3   rob(empty, $bag) <-> flee($bag)
rob(empty, item(diamonds, item(cash, item(gold, empty))))' "$OUT"
run "blame --steps 0" "$T/heist" --blame --steps 0 --input 'flee(empty)'
eq "blame --steps 0 status" 0 "$RC"
eq "blame --steps 0 stays put" 'flee(empty)' "$OUT"
run "blame --steps beyond the beginning" "$T/heist" --blame --steps 9 --input 'flee(empty)'
eq "blame --steps beyond status" 0 "$RC"
eq "blame --steps beyond reaches you" "  because of you." "$(tail -n 1 "$T/out")"

echo "== debugger limits and failures"
# debugger COMMANDS ARGS...: feeds COMMANDS to the sanitized heist debugger.
debugger() {
    local commands=$1
    shift
    printf "$commands" | "$T/heist" --debug "$@" >"$T/out" 2>"$T/err"
    RC=$?
    OUT=$(cat "$T/out")
}
debugger 'break 3\ndelete 3\nbreak 3\nc\nq\n' --limit 2 --input 'enter(empty)'
has "a line number is not a step count" "breakpoint on line 3" "$OUT"
has "delete takes the same line" "deleted the breakpoint on line 3" "$OUT"
lacks "the line is not clamped" "breakpoint on line 2" "$OUT"
START='enter(item(a, item(b, empty)))'
END='flee(item(b, item(a, empty)))'
for command in "step 5" rewind "sorry 5"; do
    input=$START
    [ "$command" = "step 5" ] || input=$END
    debugger "$command\nq\n" --limit 1 --input "$input"
    eq "$command at the limit status" 0 "$RC"
    has "$command says it hit the limit" "Stopped at the step limit." "$OUT"
done
debugger 'step 2\nsorry 2\nq\n' --limit 2 --input 'enter(empty)'
lacks "the steps asked for are not a limit" "step limit" "$OUT"
debugger 'step 9\nrewind\nq\n' --limit 2 --input 'enter(empty)'
lacks "an ending at the limit is an ending" "step limit" "$OUT"
has "and is said to be one" "This is an ending." "$OUT"
for ending in 'q\n' ''; do
    fresh_world
    printf "b 2\np\n$ending" | (cd "$T/world" && "$T/breakup" --debug --ledger L \
        --input 'sent(did(fake, nothing))' >"$T/out" 2>"$T/err")
    eq "debugger keeps the world's refusal" 5 $?
    has "the refusal was reported" "cannot prove I did" "$(cat "$T/err")"
    lacks "debugger refusal leaks nothing" "LEAK" "$(cat "$T/err")"
    printf "n\n$ending" | REGRET_FAIL_ALLOC_AT=4 "$T/heist" --debug --input 'enter(empty)' >/dev/null 2>"$T/err"
    eq "debugger keeps out of memory" 8 $?
    has "debugger was out of memory" "out of memory" "$(cat "$T/err")"
done

echo "== fixtures are read when they are used"
F=$T/unused
mkdir "$F"
printf 'f($x) <-> g($x)\n' >"$F/p.oops"
printf '\0' >"$F/p.out"
run "malformed .out, explicit input" "$REGRET" "$F/p.oops" --input a
eq "malformed .out, explicit input status" 0 "$RC"
eq "malformed .out, explicit input result" a "$OUT"
printf 'f(x)' >"$F/p.in"
run "malformed .out, forward" "$REGRET" "$F/p.oops"
eq "malformed .out, forward result" 'g(x)' "$OUT"
run "malformed .out, backward" "$REGRET" --sorry "$F/p.oops"
eq "malformed .out, backward status" 3 "$RC"
printf '\377' >"$F/p.in"
printf 'g(y)' >"$F/p.out"
run "malformed .in, backward with .out" "$REGRET" --sorry "$F/p.oops"
eq "malformed .in, backward result" 'f(y)' "$OUT"
for flags in "" --sorry; do
    # shellcheck disable=SC2086
    run "malformed .in, explicit input $flags" "$REGRET" $flags "$F/p.oops" --input a
    eq "malformed .in, explicit input status" 0 "$RC"
done
run "therapy still checks both" "$REGRET" therapy "$F/p.oops"
eq "therapy malformed fixture status" 3 "$RC"
run "build still embeds both" "$REGRET" build "$F/p.oops" -o "$F/p"
eq "build malformed fixture status" 3 "$RC"

printf 'a <-> b\n' >"$F/lone.oops"
printf 'c\n' >"$F/lone.in"
run "lone rule forward" "$REGRET" "$F/lone.oops"
eq "lone rule forward result" c "$OUT"
run "lone rule backward" "$REGRET" --sorry "$F/lone.oops"
eq "lone rule backward result" c "$OUT"
sanitized "$F/lone.oops" "$F/lone" || fail "lone rule build"
run "lone rule binary backward" "$F/lone" --sorry
eq "lone rule binary backward result" c "$OUT"

echo "== the empty name"
printf '"" <-> b\n' >"$T/empty.oops"
run "empty name check" "$REGRET" check "$T/empty.oops"
eq "empty name check status" 0 "$RC"
sanitized "$T/empty.oops" "$T/empty" || fail "empty name build"
run "empty name forward" "$T/empty" --input '""'
eq "empty name forward result" b "$OUT"
run "empty name backward" "$T/empty" --sorry --input b
eq "empty name backward result" '""' "$OUT"
run "empty name default" "$T/empty"
eq "empty name default result" b "$OUT"
run "empty name rehearsal" "$T/empty" --rehearse --input '""'
has "empty name round trip" "Round trip: exact" "$OUT"
run "empty name in input only" "$T/heist" --steps 0 --input 'enter(item("", empty))'
eq "empty name prints canonically" 'enter(item("", empty))' "$OUT"

echo "== therapy suggests unused names"
printf 'p(a) <-> q\np_2(x, y) <-> s\np(a, b) <-> r\n' >"$T/clash.oops"
run "therapy clash" "$REGRET" therapy "$T/clash.oops"
has "therapy skips an existing name" "Have you tried:    p_2_2(a, b) <-> r" "$OUT"

echo "== growable buffers"
eq "no typed pointer is written through void **" 0 "$(grep -c '(void \*\*)' runtime/regret_rt.c)"
# Symbols, parser stacks, printing, copying and comparing all reallocate.
run "every buffer grows" "$T/heist" --steps 3 --detect-cycles --input-file "$T/vault10k"
eq "every buffer grows status" 0 "$RC"

echo "== the outbox, adversarially"
# Started with SIGCHLD ignored, the runtime must restore it, or it may lose the
# outbox's status (Linux does; macOS does not, but still passes the setting on).
cat >"$T/nochld.c" <<'EOF'
#include <signal.h>
#include <unistd.h>
int main(int argc, char **argv) {
    (void)argc;
    signal(SIGCHLD, SIG_IGN);
    execv(argv[1], argv + 1);
    return 99;
}
EOF
# An outbox that fails if it was handed an ignored SIGCHLD.
cat >"$T/chld-outbox.c" <<'EOF'
#include <signal.h>
#include <stdio.h>
int main(void) {
    struct sigaction now;
    sigaction(SIGCHLD, NULL, &now);
    while (getchar() != EOF) {
    }
    return now.sa_handler == SIG_IGN;
}
EOF
clang -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror "$T/nochld.c" -o "$T/nochld" || fail "nochld"
clang -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror "$T/chld-outbox.c" -o "$T/chld-outbox" || fail "chld-outbox"
fresh_world
run "outbox with SIGCHLD ignored" world "$T/nochld" "$T/breakup" --input "$DRAFT" --outbox "$T/chld-outbox"
eq "outbox with SIGCHLD ignored status" 0 "$RC"
eq "outbox with SIGCHLD ignored records did" "attempting($REQUEST)
did($REQUEST)" "$(ledger)"

fresh_world
PATH="$T:$PATH" run "outbox found on PATH" world "$T/breakup" --input "$DRAFT" --outbox post
eq "outbox found on PATH status" 0 "$RC"
eq "outbox on PATH received it" "$REQUEST" "$(cat "$T/world/mail")"

# A request far larger than a pipe holds.
awk 'BEGIN { printf "draft(ex, "; for (i = 0; i < 60000; i++) printf "w("; printf "z"
             for (i = 0; i <= 60000; i++) printf ")"; printf "\n" }' >"$T/big"
printf '#!/bin/sh\nexit 0\n' >"$T/shrug"
printf '#!/bin/sh\nexit 1\n' >"$T/bounce"
printf '#!/bin/sh\ncat >/dev/null\n' >"$T/swallow"
chmod +x "$T/shrug" "$T/bounce" "$T/swallow"
# kinds: the record kinds in the ledger, in order.
kinds() { ledger | sed 's/(.*//' | tr '\n' ' '; }
fresh_world
run "large request, read" world "$T/breakup" --input-file "$T/big" --outbox "$T/swallow"
eq "large request is delivered" "attempting did " "$(kinds)"
fresh_world
run "large request, unread" world "$T/breakup" --input-file "$T/big" --outbox "$T/shrug"
eq "unread request status" 5 "$RC"
eq "unread request is not recorded as done" "attempting " "$(kinds)"
has "unread request is explained" "without taking the whole request" "$ERR"
fresh_world
run "large request, bounced" world "$T/breakup" --input-file "$T/big" --outbox "$T/bounce"
eq "bounced request status" 5 "$RC"
eq "bounced request failed" "attempting failed " "$(kinds)"

fresh_world
printf 'touch "%s/world/ran-by-sh"\n' "$T" >"$T/noshebang"
chmod +x "$T/noshebang"
run "outbox without a shebang" world "$T/breakup" --input "$DRAFT" --outbox "$T/noshebang"
eq "outbox without a shebang status" 5 "$RC"
eq "outbox without a shebang failed" "attempting failed " "$(kinds)"
[ ! -e "$T/world/ran-by-sh" ] && pass || fail "a shell ran the outbox"
fresh_world
PATH="$T:$PATH" run "no shebang, found on PATH" world "$T/breakup" --input "$DRAFT" --outbox noshebang
eq "no shebang on PATH status" 5 "$RC"
[ ! -e "$T/world/ran-by-sh" ] && pass || fail "a shell ran the outbox from PATH"

# exec, so that killing the outbox leaves nothing behind.
printf '#!/bin/sh\necho $$ >"%s/pid"\nexec sleep 30\n' "$T" >"$T/hang"
chmod +x "$T/hang"
for input in --input "--input-file"; do
    fresh_world
    if [ "$input" = --input ]; then term=$DRAFT; else term=$T/big; fi
    began=$SECONDS
    REGRET_OUTBOX_TIMEOUT_MS=200 run "hung outbox $input" world "$T/breakup" "$input" "$term" --outbox "$T/hang"
    eq "hung outbox status" 5 "$RC"
    [ $((SECONDS - began)) -lt 15 ] && pass || fail "hung outbox was not cut off"
    has "hung outbox is explained" "did not finish within 200 ms" "$ERR"
    eq "hung outbox stays unresolved" "attempting " "$(kinds)"
done
# Long enough for the script to say who it is, however slowly it starts.
fresh_world
rm -f "$T/pid"
REGRET_OUTBOX_TIMEOUT_MS=3000 run "killed outbox" world "$T/breakup" --input "$DRAFT" --outbox "$T/hang"
eq "killed outbox status" 5 "$RC"
[ -s "$T/pid" ] && pass || fail "the hung outbox never started"
kill -0 "$(cat "$T/pid")" 2>/dev/null && fail "hung outbox is still running" || pass

# With stderr closed there is nowhere to deliver the notice, and the ledger
# must not be opened in its place.
fresh_world
(cd "$T/world" && "$T/breakup" --input "$DRAFT" >"$T/out" 2>&-)
eq "closed stderr status" 5 $?
eq "closed stderr delivers nothing" "attempting($REQUEST)
failed($REQUEST)" "$(ledger)"
fresh_world
(cd "$T/world" && "$T/breakup" --input "$DRAFT" --outbox "$T/post" >"$T/out" 2>&-)
eq "closed stderr with an outbox status" 0 $?
eq "closed stderr keeps the ledger clean" "attempting($REQUEST)
did($REQUEST)" "$(ledger)"

echo "== a record written but not synced is not a record unwritten"
# The runtime once more, with an fsync that fails on request.
cat >"$T/fsync.h" <<'EOF'
#include <unistd.h>
int test_fsync(int fd);
#define fsync(fd) test_fsync(fd)
EOF
cat >"$T/fsync.c" <<'EOF'
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>
int test_fsync(int fd) {
    static int calls;
    const char *at = getenv("TEST_FSYNC_FAILS_AT");
    if (at != NULL && ++calls == atoi(at)) {
        errno = EIO;
        return -1;
    }
    return fsync(fd);
}
EOF
# shellcheck disable=SC2086
clang -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror $SAN -include "$T/fsync.h" -c runtime/regret_rt.c -o "$T/rt.fsync.o" &&
    clang -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror $SAN -c "$T/fsync.c" -o "$T/fsync.o" &&
    clang $SAN "$T/breakup.san.ll" "$T/rt.fsync.o" "$T/fsync.o" -o "$T/unsynced" || fail "unsynced build"
fresh_world
TEST_FSYNC_FAILS_AT=1 run "attempting unsynced" world "$T/unsynced" --input "$DRAFT" --outbox "$T/post"
eq "attempting unsynced status" 5 "$RC"
has "attempting unsynced sends nothing" "nothing was sent" "$ERR"
has "attempting unsynced needs reconciling" "Reconcile the ledger by hand" "$ERR"
eq "attempting unsynced ran no outbox" "breakup.evidence" "$(ls "$T/world")"
fresh_world
TEST_FSYNC_FAILS_AT=2 run "did unsynced" world "$T/unsynced" --input "$DRAFT"
eq "did unsynced status" 5 "$RC"
has "did unsynced may be on disk" "may have reached disk" "$ERR"
has "did unsynced needs reconciling" "Reconcile the ledger by hand" "$ERR"
lacks "did unsynced is not called unrecorded" "could not record" "$ERR"
eq "did unsynced" "attempting did " "$(kinds)"
TEST_FSYNC_FAILS_AT=1 run "apology unsynced" world "$T/unsynced" --sorry --input "$SENT"
eq "apology unsynced status" 5 "$RC"
has "apology unsynced may be on disk" "may have reached disk" "$ERR"
has "apology unsynced needs reconciling" "Reconcile the ledger by hand" "$ERR"
lacks "apology unsynced is not called unrecorded" "no apology was recorded" "$ERR"
eq "apology unsynced is in the ledger" "attempting did apology " "$(kinds)"
fresh_world
TEST_FSYNC_FAILS_AT=2 run "failed unsynced" world "$T/unsynced" --input "$DRAFT" --outbox "$T/bounce"
eq "failed unsynced status" 5 "$RC"
has "failed unsynced needs reconciling" "Reconcile the ledger by hand" "$ERR"

# A write that fails for real: a file size limit that the next record would pass.
# full_ledger ROOM FIRST_LINE: a ledger with only ROOM bytes left below 1 KiB.
full_ledger() {
    fresh_world
    local used=$((${#2} + 1))
    [ -n "$2" ] && printf '%s\n' "$2" >"$T/world/breakup.evidence" || used=0
    printf '%*s\n' $((1024 - $1 - used - 1)) '' >>"$T/world/breakup.evidence"
}
# limited ARGS...: output through pipes, which the limit does not touch.
limited() { (cd "$T/world" && trap '' XFSZ && ulimit -f 1 && exec "$T/breakup" "$@") 2>&1 | cat; }
line="attempting($REQUEST)"
full_ledger $((${#line} + 1)) ""
has "did cannot be written" "was sent, but the ledger could not record it" "$(limited --input "$DRAFT")"
full_ledger 0 "did($REQUEST)"
has "apology cannot be written" "no apology was recorded" "$(limited --sorry --input "$SENT")"
full_ledger 0 ""
has "attempting cannot be written" "nothing was sent" "$(limited --input "$DRAFT")"

echo "== friday-deploy"
FRIDAY=$ROOT/build/friday-deploy
PAGE='page(oncall, incident(alex, "quick hotfix"))'
MONDAY=$(cat examples/friday_deploy.in)
INCIDENT=$(cat examples/friday_deploy.out)
evidence_before=$(find "$ROOT" -name '*.evidence')
run "friday check" "$REGRET" check examples/friday_deploy.oops
eq "friday check status" 0 "$RC"
rm -f "$FRIDAY"
make -s friday-deploy >/dev/null || fail "make friday-deploy"
[ -x "$FRIDAY" ] && pass || fail "build/friday-deploy"

run "friday dry" "$FRIDAY" --dry-run --ledger "$T/friday.dry"
eq "friday dry status" 0 "$RC"
eq "friday dry matches .out" "$INCIDENT" "$OUT"
run "friday dry sorry" "$FRIDAY" --sorry --dry-run --ledger "$T/friday.dry" --input "$OUT"
eq "friday dry sorry status" 0 "$RC"
eq "friday dry sorry matches .in" "$MONDAY" "$OUT"
[ ! -e "$T/friday.dry" ] && pass || fail "a dry run wrote a ledger"

# The three changes go onto the applied pile without a single allocation.
allocs() {
    "$FRIDAY" --dry-run --steps "$1" 2>&1 >/dev/null | sed -n 's/.*total_allocs=\([0-9]*\).*/\1/p'
}
eq "friday loop allocates nothing" "$(allocs 1)" "$(allocs 4)"

run "friday live" "$FRIDAY" --outbox examples/pager.sh --ledger "$T/friday.ledger"
eq "friday live status" 0 "$RC"
eq "friday live keeps stdout clean" "$INCIDENT" "$OUT"
has "friday pages" "PAGER ALERT (5:01 PM FRIDAY): $PAGE
On-call has been woken up. There is no un-ringing this bell." "$ERR"
eq "friday forward ledger" "attempting($PAGE)
did($PAGE)" "$(cat "$T/friday.ledger")"
run "friday sorry" "$FRIDAY" --sorry --ledger "$T/friday.ledger"
eq "friday sorry status" 0 "$RC"
eq "friday sorry restores" "$MONDAY" "$OUT"
has "friday refusal" "regret: I cannot un-send $PAGE.
        I have written an apology in $T/friday.ledger instead." "$ERR"
eq "friday apology ledger" "attempting($PAGE)
did($PAGE)
apology($PAGE)" "$(cat "$T/friday.ledger")"
run "friday second sorry" "$FRIDAY" --sorry --ledger "$T/friday.ledger"
eq "friday apologises only once" 5 "$RC"

run "friday blame" "$FRIDAY" --blame
eq "friday blame status" 0 "$RC"
eq "friday blame reaches the start" "$MONDAY
  because of you." "$(tail -n 2 "$T/out")"

printf 'continue\nrewind\nquit\n' | "$FRIDAY" --debug >"$T/out" 2>/dev/null
eq "friday debug status" 0 $?
has "friday debug reaches the incident" "$INCIDENT" "$(cat "$T/out")"
eq "friday debug rewinds" "$MONDAY" "$(tail -n 1 "$T/out")"
eq "friday leaves no evidence behind" "$evidence_before" "$(find "$ROOT" -name '*.evidence')"

printf '\n%d passed, %d failed\n' "$PASSED" "$FAILED"
[ "$FAILED" -eq 0 ]
