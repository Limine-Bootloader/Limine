# Contributing to Limine

Thanks for wanting to contribute to the project. This document covers some
requirements and overall style and conventions that should be followed. Please
read it carefully before submitting contributions.

The code, its comments, the documentation, and the commits follow the style
guides at <https://github.com/Mintsuki/style>: `C_STYLE.md`, `ASM_STYLE.md`,
and `GIT_STYLE.md`. They are part of these requirements, and this document
only adds what is particular to Limine.

## AI-assisted contributions

AI-assisted contributions are allowed, subject to "AI-assisted commits" in
`GIT_STYLE.md`: a human drives the work and answers for it, AI assistance is
disclosed when asked about, and no commit credits an AI assistant.

## Reviewable submissions

Submissions must be reviewable, whether a person or a tool wrote them.

- Completely unreviewed and/or fully-automated submissions are not accepted.
- Nor are major features, or other changes of many, many lines, in a form
  that is practically unreviewable. Split such work into separate, digestible
  pull requests, each targeting one part of it (preferred), or, at the very
  least, into such separate commits within a single pull request (discouraged,
  but not banned). Commits that mix it all together are rejected, even where
  the whole is technically one logical change.

## C standard

For the bootloader proper, C11 with GNU extensions (AKA `gnu11`) and other
common extensions is used, where "common" means any extension that has been
supported by both GCC and Clang for a number of years (ideally 5 or more).

For build and host tools (i.e. C code under `tools/` and `host/`), strictly
conforming C99 with no extensions must be used.

## Style

`make lint`, in a tree configured with `--enable-tests`, runs the guides'
linter, at the commit that Limine uses, and reports what the work tree brings
since `origin/trunk`, or since the revision that `LINT_SINCE` gives (e.g.
`make lint LINT_SINCE=HEAD~1`): anything on the lines that changed, and what a
change causes elsewhere, such as an include that it leaves unused, but nothing
that comes of a `git revert`. It needs Git, Clang with its Python bindings,
`llvm-mc`, GCC, and Python 3.13 or later. CI runs it on every push and pull
request, and fails where it finds anything.

Some older code predates the guides. New or modified code follows them
regardless.

The linter's exceptions are in the `style_lint.toml` of each part of the tree.
Add one only where the code is right as it is, with the reason, never to get
unfinished work past the linter.

What is particular to Limine:

- The bootloader's sources and headers are in `common/`, on the include path,
  rather than in a `src/`.
- The headers in `common/libc-compat/` are for the libraries that Limine
  builds, such as libfdt. Limine's own code includes `<lib/libc.h>` instead,
  but for `common/lib/libc.c`, which defines what they declare.
- A library is included by its public headers alone, never by those that they
  include in turn: `<efi.h>`, not `<efi/efierr.h>`, `<libfdt.h>`, not
  `<libfdt_env.h>`, and `<flanterm.h>`, not `<flanterm_private.h>`.
- GNU assembler sources are named after what they are built for, as in
  `spinup.asm_aarch64`, rather than `.S`.
- Do not add per-file license headers.
- Do not edit fetched, generated, or vendored files: anything not in
  `git ls-files`, which includes everything `./bootstrap` pulls in, and files
  checked in unchanged from another project, such as the autoconf-archive
  macros in `m4/`. Code adapted from other projects within the tree may be
  edited like any other, but keep its license notices intact.
- The structures of an external specification may keep the `typedef`s it gives
  them, such as the PE/COFF ones in `common/lib/pe.c`, and so does the
  `pagemap_t` that `common/mm/vmm.h` defines for each architecture.
- A function exists only on the ports that have a use for it: its header
  declares it there alone, and the code that calls it is under an `#if` too.
  Never does a stub, whether a function or a macro, stand in for it on the
  other ports to spare its callers that `#if`, unless there is an extremely
  good reason for one:

  ```c
  // Banned: a stub on the ports that have no use for the function.
  #if defined(UEFI)
  bool disk_connect_all(void);
  #else
  static inline bool disk_connect_all(void) {
      return false;
  }
  #endif

  // Allowed: the function is not there, and its caller knows.
  #if defined(UEFI)
  bool disk_connect_all(void);
  #endif

  #if defined(UEFI)
      if (volume == NULL && disk_connect_all()) {
          volume = volume_get_by_guid(&guid);
      }
  #endif
  ```

- On RISC-V, the frame pointer is `s0`, never `fp`, which GNU as only knows
  from 2.32 on, in `asm` and in assembly sources alike.
- NASM sources follow the guides in all that their syntax shares with GNU
  as's, such as line lengths, comments, and prose, and mirror the file they
  are in for the rest. The linter does not read them. They size a return with
  an `o16`, `o32`, or `o64` prefix, never a suffix (e.g. `o64 retf`, not
  `retfq`), as nasm only knows the suffixes from 2.14 on, and compare nothing
  outside the preprocessor, as nasm only takes comparisons there from 2.15 on.
- Where the guides leave room, match the surrounding code.

The checks hold all code, older code included, to the few rules that none of
it breaks. `checks/check-style` checks just these, without building anything.

## Tests

Any new code, or any other addition or change to Limine, must come with tests
for it in the same commit, added to the test suite (the checks in `checks/`,
run by `make check` in a tree configured with `--enable-tests`), unless there
is an extremely good justification for them not to exist. CI runs the checks on
every push and pull request.

The checks are for Limine and its host tools working as they should, not for
how they are built: the build system (`configure`, the makefiles, and the
scripts that the build runs) and the like have no checks, and changes to them
come without any.

## Commit conventions

The rules of `GIT_STYLE.md` are hard rules, not suggestions: a commit that
breaks one is not merged, whatever wrote it. Re-read them immediately before
writing each commit message.

CI checks the commits of each pull request against them with
`.github/scripts/check_commit_messages.py`, which can be run before pushing:
`--range trunk..HEAD` checks the commits a branch adds to `trunk`, and
`--message-file FILE` a message not yet committed.

In Limine, the `<area>` of a commit message is:

- For the bootloader, the path to the `{.c,.h}` pair inside `common/` (e.g.
  `lib/acpi:` or `drivers/gop:`).
- For host tools, `host/<name>:`, and for build-time tools, `tools/<name>:`.
- For BIOS stage 1, `stage1/{cd,hdd,pxe,decompressor,gdt}:`.
- For the test suite and nothing else, `checks:`. The checks that come with a
  change are never named: a fix to `drivers/gop` with checks for it is
  `drivers/gop:`, not `drivers/gop, checks:`.

## Merging pull requests

Pull requests are to be merged by a merge commit ("Create a merge commit" on
GitHub), with the message that GitHub gives it by default, to which the commit
conventions do not apply.

"Squash and merge" is allowed if and only if the history of the pull request is
judged to be too messy to be merged as it is, ideally after its author has been
asked to clean it up. The message of the squashed commit follows the commit
conventions.

No other way of merging is allowed, "Rebase and merge" included.

## Stable branches

Everything new lands on `trunk`, whether it is meant for a stable branch (e.g.
`v12.x`) or for `trunk` alone. Once a new stable release is wanted, what is to
go into it is backported from `trunk` to the stable branch:

- Commits are picked with `git cherry-pick -x`, which adds the line that says
  which commit each was cherry picked from. Whoever picks a commit also signs
  off on it, with `-s`, unless it already has their sign-off: no commit has the
  same sign-off twice.
- Only proper commits are picked, never merge commits, and in the order that
  they have on `trunk`.
- A commit that a later one on `trunk` reverts is not picked, and neither is
  its revert, unless the stable branch already has the commit, which then takes
  the revert too.
- What has to differ on the stable branch, such as where a commit conflicts
  with it, is changed as part of the picked commit. Its body then always says
  what differs from the commit on `trunk`, unless that is only the simple,
  mechanical resolution of a conflict. This note takes at most three lines,
  besides those of the body that the commit already has.
- Where the picked commit no longer does what its subject says, such as where
  only a part of it is taken, the subject is reworded to say what it does on
  the stable branch.
