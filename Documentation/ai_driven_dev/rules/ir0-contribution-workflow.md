<!-- IR0 AI dev rule: ir0-contribution-workflow -->
<!-- alwaysApply: true -->
<!-- description: How a change reaches dev — a contributor's pull request, or the maintainer's direct integration -->

# IR0 — From a change to `dev`

`CONTRIBUTING.md` is the guide for people. This is what an agent does with it.

## Whose tree is it?

Look before the first commit: `git remote -v`.

- **A contributor's.** `origin` is a fork, or the person cannot push to
  `IRodriguez13/IR0`. Follow the next section.
- **The maintainer's.** The person says so and pushes to both remotes. Follow
  `ir0-integration-flow.md`: no pull request.

When in doubt, it is a contributor's: a pull request harms nobody.

## Contributor

1. An issue first for anything larger than a small fix, or for a change to
   what programs see. Read its comments: someone may be on it already.
2. Branch from an up to date `upstream/dev`, one subject per branch.
3. Work under the rules that apply; a bug fix has its red and green runs
   (`ir0-bugfix-red-green-proof.md`).
4. `make ctr` ends in `CTR_OK`; `make agent-fast` too when C or Rust changed.
5. Commits as in `ir0-git-commit-hygiene.md`, in the contributor's name.
6. Show the person the diff and the text of the pull request, and wait for
   their yes: pushing and opening it are public and in their name.
7. Open it with the base branch given, since GitHub offers `master`:

   ```bash
   gh pr create --repo IRodriguez13/IR0 --base dev
   ```

   The text says what changed and why, the commands that ran with their
   result, and what was not tested.
8. Answer a review with new commits. Do not rewrite what was reviewed unless
   the maintainer asks.

## Never

- A pull request or a push to `master` or `stable`.
- Merging a pull request: the maintainer does.
- Saying that a test ran when it did not.
