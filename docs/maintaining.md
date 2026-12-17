# Maintainer Policies

This page records the working policies for cutting CWIST releases, handling
vendored dependencies, and writing the docs. `CONTRIBUTING.md` covers what a
contributor needs to open a PR; this page covers what a maintainer needs to
ship one. Where the two overlap, `CONTRIBUTING.md` "Releases and patch
releases" lists the gates a release must pass and this page describes how
the release is put together.

## Release scope

Every known open fix goes into the release. Nothing is left out without the
maintainer's explicit decision.

Before a tag is created, list every open item for the release line:

- open issues that apply to the release line,
- items marked as not done or as follow-up in the bodies of merged PRs,
- conformance gaps that are recorded as expected failures.

Each item on that list is either fixed in the release or deferred by an
explicit maintainer decision. A deferral is written down in the issue and in
the release notes, with the reason. Describing an unfinished fix as a known
limitation in the release notes does not replace that decision.

Time pressure is not a reason to narrow the scope. A fix that is still in
progress when the release is due is finished first, or the maintainer
decides to release without it. Security fixes are never deferred this way.

The WebTransport gaps described in "WebTransport" below are deferred by a
standing decision and do not need to be raised again for each release.

## Dependencies

Vendored dependencies are the Git submodules under `lib/`. The commit a
submodule points at is its pin.

### main and LTS track official upstream releases

On `main` and on the LTS line, each submodule pins an official upstream
release of that dependency, unmodified. `lib/lsquic` follows upstream
`litespeedtech/lsquic`. The only exception is an urgent fix that upstream
has not shipped yet, and that fix is carried as a patch, not as a fork.

### Urgent fixes live in `patches/`

A fix that upstream lacks is kept in the CWIST tree under
`patches/<dependency>/`, for example `patches/lsquic/`. `patches/README.md`
describes the file layout and the header each patch carries.

- The patches are applied when the library is built and when the source
  tarball is created with `make dist`, so a build from Git and a build from
  the tarball use the same dependency source.
- The submodule itself stays pristine: its pin is an upstream commit and
  its working tree is not committed in a modified state.
- Every patch is upstream-first. It is small, it is written so that upstream
  can take it, and it is submitted upstream when it is added here.
- A patch is deleted as soon as the pinned upstream release contains the
  fix.

### Pin changes are called out

Any change to a submodule pin on `main` or the LTS line is stated in the PR
description and in the release notes: the dependency, the old and the new
revision, and the reason. The same applies when a file under `patches/` is
added, changed, or removed. A pin never moves as a side effect of another
change.

Before tagging, compare the pins with the previous release and check that
every difference is in the release notes:

```sh
git diff --submodule=short <previous-tag> HEAD -- lib/
```

### dev may carry an experimental fork

`dev` pins a different `lib/lsquic` revision on purpose: a fork that carries
the draft WebTransport work described in `DEV_LSQUIC.md`. This is
intentional and is not aligned with `main`. A fix that `dev` receives through
its lsquic fork does not reach `main` by copying the pin. It is ported to
CWIST's own code or carried as a patch under `patches/lsquic/`.

`dev` uses the same patch mechanism on top of its pin. A new lsquic fix for
`dev` is a patch in its `patches/lsquic/`, not a commit on the fork. The two
branches keep separate sets of patches.

## WebTransport

Full WebTransport support (issue #17) is not pursued on `main`.

- No fork of lsquic's draft WebTransport or HTTP datagram code goes into
  `main` or the LTS line. This includes a WebTransport client built on that
  code.
- HTTP/3 fixes are made in CWIST's own code. An lsquic change is acceptable
  only when it is a minimal RFC 9114 conformance fix that upstream can take
  and that cannot be made in CWIST. It is carried as a patch under
  `patches/lsquic/`.
- WebTransport and datagram conformance gaps that would need changes to
  lsquic's draft code stay recorded as expected failures.

The experimental WebTransport server and client stay on `dev`.

## Release process

### From dev to main

Fixes land on `dev` through PRs. A maintainer then opens a PR against `main`
that cherry-picks the reviewed commits. `main` and `dev` have diverged, so a
cherry-pick may need to be ported to the code on `main`. The PR says so when
it does.

### Tagging a main release

1. Create an annotated tag `vX.Y.Z` on `main` with the message
   `CWIST vX.Y.Z`.
2. Publish the GitHub release from that tag and mark it as the latest
   release. Publishing triggers `.github/workflows/release-assets.yml`,
   which attaches the prebuilt binaries.
3. Create the source tarball by hand. CI does not build it. In a checkout of
   the tag whose submodules match the recorded pins, run:

   ```sh
   make dist VERSION=X.Y.Z
   ```

   Upload `dist/cwist-X.Y.Z.tar.gz` to the release.

### LTS patch releases

The v4 LTS line receives the fixes that apply to it as dated patch releases.

- Branch: `patch/v4-YYYYMMDD`, created from the previous `v4-patch-*` tag.
- Tag: an annotated tag `v4-patch-YYYYMMDD` with the message
  `CWIST v4 LTS patch YYYY-MM-DD`. A further patch on the same day adds
  `-p1`, `-p2`, and so on to the branch and the tag.
- Release: published from that tag and not marked as the latest release.
- Source tarball: `make dist VERSION=4-patch-YYYYMMDD`, which produces
  `dist/cwist-4-patch-YYYYMMDD.tar.gz`, uploaded by hand.

A backport is adapted to the LTS code and never adds public API there. Parts
of a fix that touch modules the LTS line does not have are left out and
noted in the release.

CI does not run on `patch/*` branches, so local verification is the only
gate. Before tagging, run all of the following on the patch branch:

```sh
make WERROR=1 test
make SANITIZE=address,undefined test
make tsan-test
```

### Homebrew tap

The tap is the repository `c4punks/homebrew-cwist`.

- `Formula/cwist.rb` tracks the latest `main` release. Update `url`,
  `sha256`, and the `VERSION=` argument of both `make` commands.
- Each LTS patch gets its own formula `Formula/cwist@4.YYYYMMDD.rb`, with
  the class name `CwistAT4YYYYMMDD` and `version "YYYYMMDD"`.
- Commit message: `Release CWIST X.Y.Z and v4 LTS patch YYYY-MM-DD`.
- `packaging/homebrew/cwist.rb` in this repository mirrors
  `Formula/cwist.rb` and is updated in the same step.

Before pushing the tap, check that the uploaded tarball builds and installs
with `CWIST_SQLITE_FTS5=1`, and that the test program in the formula links
through `pkg-config`.

## Docs language

English is the base language. Write or change the English page first.
Everything in the repository outside the Korean docs is English and plain
ASCII: source comments, commit messages, PR text, release notes, READMEs,
and patch headers.

Every page under `docs/` has a Korean edition under `docs/ko/` at the same
relative path. The single-page tutorial `docs/tutorial/cwist_tutorial.md`
has its Korean edition at `docs/tutorial/korean/cwist_tutorial.md`.

- The Korean edition is a complete 1:1 translation of the English page:
  every section, paragraph, table, list item, note, code block, and code
  comment. Nothing is missing and nothing is extra.
- A PR that changes an English page updates the Korean page in the same PR.
- If the Korean page has correct content that the English page lacks, add
  it to the English page first and keep it in both.

The Korean must read as natural Korean. Do not use:

- em dashes or emoji,
- English punctuation habits such as semicolons, a hyphen between spaces
  used for an aside, alternatives joined by a slash, and colons or
  parentheses placed where Korean would not use them,
- a phonetic transcription of an English word where an established Korean
  term exists,
- Chinese or Japanese expressions written out phonetically in Hangul,
- literal sentences that read as translated,
- forced coinages, whether built from Sino-Korean or from native Korean
  roots,
- replacement words that the Korean software industry does not actually
  use.

Use the terms Korean developers use, and use one term for one concept
across all pages. Identifiers, code, commands, header names, and RFC numbers
stay as they are.

CI enforces what can be checked mechanically.
`scripts/ci/check_docs_ko_parity.py` fails when an English page has no
Korean edition or a Korean page has no English original, when the two
differ in heading count or order, in the number of code blocks, in the
language or line count of a code block, or in the number of table rows, and
when a Korean page contains an em dash or an emoji. Review covers the rest.
