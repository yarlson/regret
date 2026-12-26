<h1 align="center">REGRET</h1>

<p align="center"><em>A programming language where every decision is reversible.</em></p>

> **Zero keywords. One operator. Infinite second chances.**
>
> *Finally, a programming language for people who have made mistakes.*

**This is a just-for-fun language, and it is a bit deranged.** It is written in
[Blood](https://github.com/anomalyco/blood), compiled to native machine code by
**LLVM 23**, and its promo film is coded in
[Bloodshot](https://github.com/anomalyco/bloodshot). The jokes are jokes. The
compiler is real.

## The film

[![Watch the REGRET promo film (68s, sound on)](assets/poster.png)](assets/regret.mp4)

**[Watch assets/regret.mp4](assets/regret.mp4)** (68 s, sound on).

It runs forward for 32 seconds, says `--sorry`, and rewinds. With the tape
counter and the apology switched off, 682/682 compared frames match their
forward twins bit for bit (7 that land exactly on a cut are skipped). With them
on, the 5:01 PM Friday on-call apology refuses to vanish.

## The pitch

- **Blood** asks what your program is allowed to do.
- **Rattle** asks whether you can prove your program is correct.
- **REGRET asks whether you can live with the consequences.**

## The entire language

```
something <-> something_else
```

That was the tour. A program is a list of these. Run it forward, or run it
backward with `--sorry`. You never write the undo, and nothing records a history
to make it work.

[`hello.oops`](examples/hello.oops), in which something is said and then unsaid:

```
silence <-> hello(world)
```

```console
$ regret examples/hello.oops
hello(world)
$ regret --sorry examples/hello.oops
silence
```

[`bool.oops`](examples/bool.oops), in which negation is its own apology:

```
not(true)  <-> false
not(false) <-> true
```

```console
$ regret examples/bool.oops --input 'not(false)'
true
$ regret --sorry examples/bool.oops --input 'true'
not(false)
```

[`heist.oops`](examples/heist.oops). Run it forward to rob a bank. Run it with
`--sorry` to return everything, in its original order.

```
enter($vault)              <-> rob($vault, empty)           # Walk in with an empty bag.
rob(item($x, $xs), $bag)   <-> rob($xs, item($x, $bag))     # Take one thing at a time.
rob(empty, $bag)           <-> flee($bag)                   # --sorry puts it all back, in order.
```

```console
$ regret examples/heist.oops
flee(item(diamonds, item(cash, item(gold, empty))))
$ regret --sorry examples/heist.oops
enter(item(gold, item(cash, item(diamonds, empty))))
```

## The compiler is a moral philosopher

You would like to shred a document.

```
shred($document) <-> confetti
```

The compiler would like a word.

```console
$ regret check examples/shredder_bad.oops
error[E001] irreversible decision

  $document has disappeared.

  Where exactly do you expect me to
  get it from when we go backwards?

  Think about what you've done.

  at examples/shredder_bad.oops:2:7
```

Very well. Keep the document.

```
shred($document) <-> confetti($document)
```

```console
$ regret examples/shredder_good.oops --input 'shred("dear diary")'
confetti("dear diary")
```

Congratulations. You've invented a terrible shredder.

It has opinions about indecision too, and it brings evidence:

```console
$ regret check tests/golden/E006.oops
error[E006] conflicted future

  tired

  could become sleep (tests/golden/E006.oops:2:1)
  or scroll (tests/golden/E006.oops:3:1)

  I will not choose your life for you.

  at tests/golden/E006.oops:3:1
```

## The entire specification, on a beer coaster

| Feature | REGRET |
| --- | --- |
| Variables | `$name`, exactly once on each side |
| Data | terms, such as `item(gold, empty)` |
| Functions | rules wearing a name tag |
| Conditionals | whichever rule matches |
| Loops | a rule that keeps matching its own result |
| Types | none to declare; shapes are inferred |
| Assignment | Doesn't exist |
| Return | Doesn't exist. When no rule matches, that's your answer |
| Exceptions | Doesn't exist |
| Keywords | Zero |
| Operators | One: `<->` |

`"quoted"` is a name with spaces in it, `#` starts a comment, and `outside` and
`inside` are not keywords, merely very influential names.

### The Three Laws

1. **Forget nothing, invent nothing.** Every variable appears exactly once on
   each side of a rule (E001, E002, E003).
2. **One future.** No term may match the left sides of two rules (E006).
3. **One past.** No term may match the right sides of two rules (E007).

Lesser ordinances: a side may not be a bare variable (E004), a name has one
arity (E005), a rule must change something (E008), evidence from the world is
untouchable (E009), and the text must parse (E010).
[`tests/golden/`](tests/golden) holds the exact wording of all ten sermons.

### Buy one direction, get the other free

| You write | You get for free | Proof |
| --- | --- | --- |
| Encoder | Decoder | [`rle.oops`](examples/rle.oops) |
| Serializer | Deserializer | [`serialize.oops`](examples/serialize.oops) |
| Reversible migration | Rollback | [`migrate.oops`](examples/migrate.oops) |
| Transaction | Compensation | [`transfer.oops`](examples/transfer.oops) |
| Bank robbery | Employment in banking | [`heist.oops`](examples/heist.oops) |

```console
$ regret examples/rle.oops --input 'encode(a(a(a(b(b(end))))))'
encoded(bs(more(one), as(more(more(one)), done)))
$ regret --sorry examples/rle.oops --input 'encoded(bs(more(one), as(more(more(one)), done)))'
encode(a(a(a(b(b(end))))))
```

## External effects: the world does not go backward

*Even REGRET cannot unsend an email to your ex.*

[`breakup.oops`](examples/breakup.oops):

```
draft($who, $words)   <-> outside(email($who, $words), nothing, sigh)
inside(sigh, $diary)  <-> sent($diary)
```

```console
$ regret examples/breakup.oops --input 'draft(ex, "i miss you")'
regret: delivering email(ex, "i miss you") (no --outbox; this notice is the delivery).
sent(did(email(ex, "i miss you"), nothing))
$ regret --sorry examples/breakup.oops --input 'sent(did(email(ex, "i miss you"), nothing))'
regret: I cannot un-send email(ex, "i miss you").
        I have written an apology in ./breakup.evidence instead.
draft(ex, "i miss you")
```

(No actual exes are contacted. Without `--outbox`, the notice *is* the
delivery.)

### `friday-deploy`, a real CLI for bad ideas

It is 5 PM on a Friday. You have a "quick hotfix" and three questionable ideas.
[`friday_deploy.oops`](examples/friday_deploy.oops) compiles to a native binary.

```console
$ make friday-deploy
$ build/friday-deploy --outbox examples/pager.sh --ledger /tmp/friday.evidence </dev/null
============================================================
PAGER ALERT (5:01 PM FRIDAY): page(oncall, incident(alex, "quick hotfix"))
On-call has been woken up. There is no un-ringing this bell.
============================================================
postmortem(applied(yolo_cache, applied(drop_indexes, applied(skip_tests, none))), did(page(oncall, incident(alex, "quick hotfix")), nothing))
```

Apologise:

```console
$ build/friday-deploy --sorry --ledger /tmp/friday.evidence </dev/null
regret: I cannot un-send page(oncall, incident(alex, "quick hotfix")).
        I have written an apology in /tmp/friday.evidence instead.
friday(alex, "quick hotfix", change(skip_tests, change(drop_indexes, change(yolo_cache, none))))
$ cat /tmp/friday.evidence
attempting(page(oncall, incident(alex, "quick hotfix")))
did(page(oncall, incident(alex, "quick hotfix")))
apology(page(oncall, incident(alex, "quick hotfix")))
```

The changes come off in reverse order. On-call stays awake: the apology is a
line in a file, not a second page.

Then comes the retrospective:

```console
$ build/friday-deploy --blame </dev/null | tail -n 4
deploy(alex, "quick hotfix", change(skip_tests, change(drop_indexes, change(yolo_cache, none))), none)
  because of examples/friday_deploy.oops:5   friday($dev, $commit, $changes) <-> deploy($dev, $commit, $changes, none)
friday(alex, "quick hotfix", change(skip_tests, change(drop_indexes, change(yolo_cache, none))))
  because of you.
```

Deploy your own mistakes:

```console
$ build/friday-deploy --input 'friday(you, "tiny css tweak", change(force_push, none))' </dev/null
regret: delivering page(oncall, incident(you, "tiny css tweak")) (no --outbox; this notice is the delivery).
postmortem(applied(force_push, none), did(page(oncall, incident(you, "tiny css tweak")), nothing))
```

## The toolchain

| Command | What it does to you |
| --- | --- |
| `regret [run] FILE` | compiles and makes the decision |
| `regret --sorry FILE` | takes it back |
| `regret check [--shapes] FILE` | judges you, optionally in detail |
| `regret build FILE [-o OUT]` | turns your choices into a native binary |
| `regret emit-ir FILE [-o OUT]` | shows the LLVM IR |
| `regret blame FILE` | explains how you got here |
| `regret therapy FILE` | talks it through, or rehearses without effects |
| `regret debug FILE` | time-travels with zero recorded history |
| `regret forget --force` | permanently disabled (exit 7) |

The debugger steps both ways. It remembers nothing and works it out from where
you are:

```console
$ printf 'step\npeek\nsorry\nquit\n' | regret debug examples/heist.oops --input 'enter(item(gold, empty))'
enter(item(gold, empty))
rob(item(gold, empty), empty)
next: rob(empty, item(gold, empty))
  by examples/heist.oops:2   rob(item($x, $xs), $bag) <-> rob($xs, item($x, $bag))
previous: enter(item(gold, empty))
  by examples/heist.oops:1   enter($vault) <-> rob($vault, empty)
enter(item(gold, empty))
```

And for those who would rather not talk about it:

```console
$ regret forget --force
regret: forget is permanently disabled.

  You can go back. You cannot make it
  not have happened.
```

## The serious computer science underneath

- **Reversible by construction.** REGRET is linear, first-order term rewriting,
  applied **at the root only**. At most one rule matches in each direction, and
  linearity means one side determines the other. Each step is a partial
  bijection, so no history is needed. (Rewriting subterms would mean remembering
  *which* subterm, and that memory is a history.)
- **Proofs with receipts.** Overlapping rules are found by Robinson unification
  with an occurs check, and the error shows you a concrete term that both rules
  claim.
- **A real compiler.** A Blood 0.0.19 frontend emits opaque-pointer LLVM 23 IR.
  Matched nodes are reused in place, so the heist and deploy loops allocate
  nothing. The good shredder's whole forward job is one store:

  ```llvm
  r1.commit:
    store i32 2, ptr %root, align 4
    ret i32 1
  ```

- **A careful runtime.** C11. Parsing, printing, comparing, cloning and
  destroying terms are iterative, so deep terms do not blow the stack. A step
  allocates everything it needs before writing anything.

Two honest footnotes. `--sorry` walks back to a **beginning**, a term no rule
produces, so if you started partway through a run you will go back further than
where you started. And reversible does not mean terminating: a program may run
in a circle (`--detect-cycles`) or forever (`--limit N`, default 1,000,000
steps).

## Quick start

You need Blood 0.0.19, the LLVM 23 tools (`clang`, `llvm-as`, `opt`, `llc`) on
`PATH`, and `make`. Developed and tested on macOS on arm64.

```console
$ make                  # builds ./regret
$ ./regret examples/heist.oops
flee(item(diamonds, item(cash, item(gold, empty))))
$ make friday-deploy    # builds build/friday-deploy
$ make test             # blood check, lint and test, then tests/e2e.sh
```

The examples above write `regret` for `./regret`.

> In scripts, pass `--input` or redirect `</dev/null`. Otherwise `regret` waits
> for a term on whatever pipe it inherited.

To rebuild the film (macOS, `ffmpeg` and `python3`):

```console
$ video/build.sh        # writes video/out/regret.mp4
$ video/build.sh proof  # just the rewind proof
```

The first run fetches a pinned Bloodshot commit and its own Blood toolchain into
`~/.cache/regret-video/bloodshot`, or uses `$BLOODSHOT_DIR`.

<details>
<summary><strong>The fine print</strong> (input, options, the outbox, exit statuses)</summary>

### Where the starting term comes from

In order: `--input` or `--input-file`; standard input, if it is not a terminal
and not blank; the companion file `FILE.in` (or `FILE.out` when going backward);
or a term synthesized from the rules. A program that touches the world has no
synthesized default.

Going backward with a `FILE.in` but no `FILE.out` starts where `FILE.in` leads,
found by a dry run. A companion is read only when it can be used: with `--input`
or `--input-file`, `run`, `--sorry`, `blame` and `debug` read neither, so a
broken one does not stop them. `build`, `emit-ir` and `therapy` check both.

### Options

| Option | `run`, `--sorry` | `blame` | `debug` |
| --- | --- | --- | --- |
| `--input TERM`, `--input-file PATH` | yes | yes | yes, but not `--input -` |
| `--limit N`, `--dry-run`, `-O0`, `-O2` | yes | yes | yes |
| `--steps N` | yes | yes | no |
| `--ledger PATH`, `--outbox CMD` | yes | no | yes |
| `--trace`, `--detect-cycles` | yes | no | no |

An option a command has no use for is a usage error, and so is an option given
as another's value: `--ledger --dry-run` is missing a ledger.

A built binary accepts the same run options. `build` also takes `--keep-ir` and
`-O0` or `-O2`. Neither `build` nor `emit-ir` writes over a program: `-o` may not
name the source, by any path or link, or any `*.oops` file.

### therapy

For a program that breaks a law, therapy explains, suggests, and exits 1. For a
lawful program it compiles and rehearses: forward without effects, back the same
number of steps, and compare. It accepts `--input`, `--input-file`, `--limit`
(10,000 by default here) and `--detect-cycles`, reads standard input only for
`--input -`, and exits 3 if `FILE.in` does not run to `FILE.out`.

### debug

Commands: `step [N]`, `sorry [N]`, `continue`, `rewind`, `print`, `blame`,
`peek`, `break LINE`, `delete LINE`, `help`, `quit`. It is dry unless you give it
`--ledger`. If a move failed, for instance because the world refused, the
debugger exits with that status when you leave.

### The outbox

Going back restores the term, not the world. A program asks for an effect by
building `outside(request, diary, then)`; the evidence comes back as
`did(request, diary)`, which your rules may carry around but may not create,
destroy or alter.

`--outbox CMD` runs `CMD` directly, without a shell, with the request and a
newline on its standard input. `CMD` is a path, or a name found on `PATH`; a
script needs its `#!` line. `--dry-run` performs nothing. `--ledger PATH` moves
the ledger.

A delivery is recorded as `did(...)` only if the whole request was written to
the outbox and it exited 0. A request small enough to wait in the pipe counts as
written even if the outbox never reads it, so exit 0 only once you have it. A
non-zero exit, or a command that cannot be run, is recorded as `failed(...)`.
Otherwise `attempting(...)` is left for you to settle, and nothing else is sent
until you do: the outbox was killed by a signal, exited 0 while part of the
request could not be written, or was still going after 30 seconds
(`REGRET_OUTBOX_TIMEOUT_MS`), when REGRET kills it. If a record is written but
cannot be synced to disk, REGRET says so and exits 5; check the ledger by hand.

### Exit statuses

| Status | Meaning |
| --- | --- |
| 0 | done |
| 1 | the program was refused |
| 2 | usage |
| 3 | bad input term or fixture |
| 4 | stopped at a cycle or a limit |
| 5 | the world refused |
| 6 | the LLVM tools or the runtime library failed or are missing |
| 7 | you asked to forget |
| 8 | I/O failure, out of memory or an internal fault |

### Environment

| Variable | Does |
| --- | --- |
| `REGRET_HOME` | where to look for `libregret_rt.a` first |
| `REGRET_MAX_DEPTH` | deepest input term accepted (default 1,000,000) |
| `REGRET_AUDIT=1` | report allocations and fail on a leak |
| `REGRET_OUTBOX_TIMEOUT_MS` | how long one delivery may take (default 30,000) |

</details>
