# Patches to vendored dependencies

`dev` pins `lib/lsquic` to the `c4punks/lsquic` fork, which carries the
draft WebTransport API described in `DEV_LSQUIC.md`. Every change CWIST
needs on top of that pin is a patch file in `patches/lsquic/`. `main` and
the LTS line use the same mechanism on an unmodified upstream release, with
their own set of patches.

## Policy

- **Patches only.** A new lsquic fix is added here, not pushed to the fork.
  The build never edits `lib/lsquic`.
- **Upstream first.** Each patch is written so it can be sent upstream, and
  the goal is to send it.
- **Delete when the pin has it.** When `dev` moves the pin to a revision
  that contains a patch's fix, that patch is deleted in the same change. If
  the revision contains only part of it, the patch is cut down to the rest.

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
Applies to: c4punks/lsquic <commit>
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
at the fork, that `lib/lsquic` is unmodified at the pinned
commit, that every patch has the header above, and that the patches apply
cleanly in order.

## Moving the pin

1. Point `lib/lsquic` at the new revision.
2. For each patch, check whether the revision already has the fix. Delete
   the patches it covers; cut down the ones it covers in part.
3. Refresh the remaining patches against the new revision: in an lsquic
   clone, `git am` them onto that commit, resolve conflicts, and run
   `git format-patch` again. Keep each CWIST header up to date.
4. Run `python3 scripts/ci/check_lsquic_patches.py`, then `make clean` and
   the test suite.
