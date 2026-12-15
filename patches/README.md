# Patches to vendored dependencies

CWIST used a modified lsquic to ship urgent fixes. Those fixes are now
managed in-tree under `patches/` on top of the official upstream release:
`lib/lsquic` pins an unmodified upstream lsquic release, and every change
CWIST still needs on top of it is a patch file in `patches/lsquic/`.

## Policy

- **Patches only.** The submodule stays the upstream release as published.
  CWIST does not pin a fork or a branch with local commits, and the build
  never edits `lib/lsquic`.
- **Upstream first.** Each patch is written so it can be sent upstream as
  is, and the goal is to send it. A patch exists here only for the time
  between CWIST needing the fix and an upstream release that has it.
- **Delete when upstream has it.** When CWIST moves the pin to an upstream
  release that contains a patch's fix, that patch is deleted in the same
  change. If the release contains only part of it, the patch is cut down
  to the rest.

## Layout

`patches/lsquic/` holds `git format-patch` output against the pinned
commit, applied in file-name order:

```text
patches/lsquic/0001-<subject>.patch
patches/lsquic/0002-<subject>.patch
...
```

Each patch starts with the upstream commit message, followed after the
`---` line by a CWIST header (`git am` and `git apply` ignore this part):

```text
CWIST patch header
Applies to: litespeedtech/lsquic <release> (<commit>)
Upstream status: not submitted yet / <upstream PR link>
Why CWIST needs it: <what breaks in CWIST without it>
Remove when: <the upstream change that makes it unnecessary>
```

## How the build uses them

The Makefile exports `lib/lsquic` (including its nested submodules, without
`.git`) into `build/lsquic/src`, applies `patches/lsquic/*.patch` there in
order with `git apply`, and builds `liblsquic.a` in `build/lsquic/build`.
CWIST compiles against the headers in `build/lsquic/src/include`.

- The copy is recreated from scratch whenever the pinned commit or any
  patch changes, so applying is idempotent and nothing is applied twice.
- A patch that does not apply stops the build with an error naming the
  patch.
- `make clean` removes `build/lsquic`.
- `make dist` ships `patches/`, and a build from the tarball applies the
  patches the same way.

`scripts/ci/check_lsquic_patches.py` checks in CI that `.gitmodules` points
at the upstream repository, that `lib/lsquic` is unmodified at the pinned
commit, that every patch has the header above, and that the patches apply
cleanly in order.

## Moving the pin

1. Point `lib/lsquic` at the new upstream release.
2. For each patch, check whether the release already has the fix. Delete
   the patches it covers; cut down the ones it covers in part.
3. Refresh the remaining patches against the new release: in an lsquic
   clone, `git am` them onto the release tag, resolve conflicts, and run
   `git format-patch` again. Keep each CWIST header up to date.
4. Run `python3 scripts/ci/check_lsquic_patches.py`, then `make clean` and
   the test suite.
