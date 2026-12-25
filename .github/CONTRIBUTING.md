# Contributing to lrvx

Code style, the pull request steps and the build options are in
[docs/how-to/contributing.md](../docs/how-to/contributing.md).
This page covers only how issues are taken and what a pull request needs.

## Taking an issue

- Open a pull request that references the issue, draft or not. The first
  one opened holds the issue. There is no need to ask in the comments first.
- A pull request that waits on its author for 7 days, with no new commits
  and no reply, releases the issue.

## What a pull request needs

- A test that fails on `main` and passes with the change.
- A green CI run. On a first pull request CI starts after a maintainer
  approves the run.
- Changes that stay inside the issue. Anything else goes into a separate
  issue.
