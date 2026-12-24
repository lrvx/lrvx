# Contributing to lrvx

Code style, the pull request steps and the build options are in
[docs/how-to/contributing.md](../docs/how-to/contributing.md).
This page covers only how issues are taken and what a pull request needs.

## Taking an issue

- Open a draft pull request that references the issue. The first draft
  pull request holds it. There is no need to ask in the comments first.
- One open issue per person at a time.
- A draft with no new commits for 14 days releases the issue.

## What a pull request needs

- A test that fails on `main` and passes with the change.
- A green CI run. On a first pull request CI starts after a maintainer
  approves the run.
- Changes that stay inside the issue. Anything else goes into a separate
  issue.
