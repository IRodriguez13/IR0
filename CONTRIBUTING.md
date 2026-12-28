# Contributing to IR0

Thank you for helping. The [good first issues](https://github.com/IRodriguez13/IR0/labels/good%20first%20issue)
are small and say where to look. For anything larger, or a change to what
programs see of the kernel, open an issue before you write the code.

En español: [CONTRIBUTING.es.md](CONTRIBUTING.es.md).

## From the first clone to the merge

1. Fork the repository on GitHub and clone your fork.
2. Make a branch from `dev`, with one subject in it:

   ```bash
   git remote add upstream https://github.com/IRodriguez13/IR0.git
   git fetch upstream
   git switch -c fix/short-name upstream/dev
   ```

3. Build, change, and test (below).
4. Open the pull request **against `dev`, never `master`**. GitHub offers
   `master` first: change the base branch.
5. The maintainer reviews it, runs the long tests and merges it into `dev`.
   `master` is updated from `dev` by the maintainer alone.

A pull request may be a draft: open one early if you want an opinion.

## Build and test

```bash
make onboard      # checks this machine, builds the kernel, runs the quick tests
make run          # starts it in QEMU
make ctr          # before every pull request: ends with CTR_OK
```

`make check-env` says which packages are missing. `make agent-fast` adds the
tests that run inside the kernel, in QEMU; run it too if you changed C or Rust
code and can. [SETUP.md](SETUP.md) has the details.

- A bug fix comes with a test that fails without it and passes with it.
- Say in the pull request what you ran, and what you could not test. "I have
  no arm64 machine" is a fine answer; the maintainer will run it.

## Commits

You are the author of your commits, and you sign them off with your own name:
`git commit -s`. The `Signed-off-by:` line says that you wrote the change, or
may pass it on, under the licence of the project
([Developer Certificate of Origin](https://developercertificate.org/)).

Messages are in English: what was wrong or missing, then how it is now.

```text
fix(tty): drop OSC sequences on the text console

Programs that print links left "]8;;file:///" on the screen: the parser knew
ESC [ and not ESC ]. It now reads up to BEL or ESC \ and drops it, as Linux.

Reported-by: Someone Else <someone@example.org>
Signed-off-by: Your Name <you@example.org>
```

The first line starts with `feat`, `fix`, `perf`, `refactor`, `test`, `docs`,
`build` or `chore`, and the part of the kernel.

Give credit with the trailers of Linux, when the person agrees to be named:
`Suggested-by:`, `Reported-by:`, `Tested-by:`, `Reviewed-by:`. `Fixes:` names
the commit that brought the bug. If a tool helped you write the change, no
trailer is needed: whoever signs it off has read it and answers for it.

## Code

- Only what the change needs, with no other cleanup in the same commit.
- C has Allman braces and tabs; follow the file you are in. Comments say why,
  not what.
- IR0 follows the system call interface of Linux. If Linux does something
  else, it is a bug in IR0: do not work around it in the program.
- Nothing pretends to work. What is missing returns the error Linux gives.
- Code for one processor stays under `arch/`; the rest does not know which one
  it runs on. `make arch-guard` checks it.
- New drivers in Rust are welcome, without `unsafe`.

`Documentation/ai_driven_dev/rules/` has the full rules, for when a review
mentions one.

## Questions

Ask in the issue, or open one. A step of this guide that did not work is a bug
too: [tell us](https://github.com/IRodriguez13/IR0/issues/67).
