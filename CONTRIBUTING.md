# How to Contribute

We'd love to accept your patches and contributions to this project. There are
just a few small guidelines you need to follow.

## Contributor License Agreement

Contributions to this project must be accompanied by a Contributor License
Agreement. You (or your employer) retain the copyright to your contribution;
this simply gives us permission to use and redistribute your contributions as
part of the project. Head over to <https://cla.developers.google.com/> to see
your current agreements on file or to sign a new one.

You generally only need to submit a CLA once, so if you've already submitted one
(even if it was for a different project), you probably don't need to do it
again.

## Code reviews

All submissions, including submissions by project members, require review. We
use GitHub pull requests for this purpose. Consult
[GitHub Help](https://help.github.com/articles/about-pull-requests/) for more
information on using pull requests.

## LLM-generated bug fixes

We prefer not to accept LLM-generated bug-fix pull requests.

OR-Tools is developed primarily inside Google's internal repository and
validated against large internal test suites, fuzzers, and performance
benchmarks that are not visible externally. As a result, external AI-generated
patches often miss subtle solver invariants or duplicate work handled by our
internal workflows, and reviewing them takes more maintainer time than fixing
the issue directly.

If you find a bug—whether manually or with the help of an AI tool—please open a
**detailed GitHub issue** instead of a pull request. The most helpful reports
include:

*   A minimal, self-contained reproducer (code snippet or model file).
*   The OR-Tools version, language, solver, and OS.
*   Expected vs. actual behavior (and any root-cause analysis you have).

We are always happy to receive thorough bug reports and will address them
internally and mirror the fix to GitHub.

## Community Guidelines

This project follows
[Google's Open Source Community Guidelines](https://opensource.google.com/conduct/).
