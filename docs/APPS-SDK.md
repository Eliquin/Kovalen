# The app SDK: apps built outside this repository

Kovalen's apps do not have to live in this repository. An app here would
mean a new Kovalen image for every fix to it, and the image would keep
growing with every app. So apps live in their own repository,
**Kovalen-apps** (https://github.com/Eliquin/Kovalen-apps), with one
folder per app. Each app goes out as one `.kapp` package, which the owner
installs with `install FILE.kapp` (or Files → Install). The first app
there is the Video Player (`video/`, K344).

This file says what this repository gives such an app: the SDK it is
built with, and the hooks that run its kernel tests on Kovalen's kernel.

## 1. The SDK: `make app-sdk`

```bash
make app-sdk
```

This builds what a musl app links against, then writes
`build/app-sdk.mk`:

* Kovalen's musl: its headers, `libc.a`, and the `kovalen-musl-gcc`
  wrapper. Programs built with it are static and carry the Kovalen mark
  (docs/MUSL.md).
* The bridge, `libkovalen-musl.a`: windows, drawing, sound and settings
  for a musl program (docs/MUSL.md section 3.1).
* FFmpeg's and dav1d's static libraries (docs/MUSL.md section 8.5).
  `tools/fetch_ffmpeg.sh` and `tools/fetch_dav1d.sh` fetch them into
  `external/` and check their checksums.

`build/app-sdk.mk` (rules in `user/musl/sdk.mk`) is a file of make
variables. **Every path in it is absolute**, so an app repository simply
includes it:

| Variable | What it is |
|---|---|
| `KOVALEN_ROOT` | this checkout |
| `KOVALEN_COMMIT` | its commit, with "(with local changes)" if the tree is dirty |
| `KOVALEN_MUSL_CC` | the compiler |
| `KOVALEN_MUSL_CFLAGS` | flags for a program using the bridge's headers |
| `KOVALEN_MUSL_LIBS` | the bridge; link it last |
| `KOVALEN_MUSL_DEPS` | files whose change means relinking, for rules |
| `KOVALEN_MAKE_KAPP` | `python3 tools/make_kapp.py`, taking `FOLDER OUT.kapp` |
| `MUSL_VERSION`, `MUSL_COPYRIGHT` | musl's version and licence file |
| `FFMPEG_VERSION`, `FFMPEG_SHA256` | the FFmpeg release and its tarball's checksum |
| `FFMPEG_CFLAGS`, `FFMPEG_LIBS`, `FFMPEG_DEPS` | to compile and link against FFmpeg |
| `FFMPEG_LICENSE`, `FFMPEG_LGPL` | FFmpeg's `LICENSE.md` and `COPYING.LGPLv2.1` |
| `DAV1D_VERSION`, `DAV1D_SHA256`, `DAV1D_COPYING` | the same for dav1d |

The file is rewritten only when its contents change, so an app's rules
can depend on it. An app that links FFmpeg statically must carry
FFmpeg's licence and a note saying where the exact source is and how to
relink it (LGPL 2.1, section 6). The Video Player's `SOURCE.txt.in` is
the model for that note.

## 2. The package

An app is a folder:

* `app.conf` (strict; `user/lib/appconf.c`): `name`, `version`,
  `program`, `title`, `icon`, `description`, optionally `terminal`.
* The program.
* Anything else it needs, such as its icon, `defaults/` and `licenses/`.

`KOVALEN_MAKE_KAPP FOLDER OUT.kapp` packs it. The result is the same
bytes at every build. The installer (`user/programs/kondensar/install.c`)
puts it in `/InstalledApps/NAME/` and hashes the folder. The kernel then
checks that hash at every start of the program.

An installed app runs by its name: for a bare name, `process.c` looks in
`/bin` first, then in the installed apps. So Files, Search and drag and
drop start it just as they start a system program. An app's name must
not be a program in `/bin`.

A settings default under `/res/defaults` is part of the image, so an app
does not get one. It has its defaults built in, as settings already
allows (`settings_get_*` with a default value). Its user settings go to
`/config/NAME.conf` as usual.

## 3. Kernel tests from another repository

Two make variables, both used only when they are set:

* `EXTRA_KTESTS=/abs/a_test.c ...` compiles those files into the kernel
  with the kernel's flags, as `build/obj-ext/<file name>.o`, so two
  apps' tests need different file names. They use `test/ktest.h` and
  `test/app_install.h`. The kernel relinks when the list changes.
* `TEST_KAPPS="/abs/a.kapp ..."` makes `tests/run-tests.sh` copy the
  packages to the test host disk's `Kovalen/extapps`. The host disk is
  64 MB, so the packages must fit beside the test clips.

`src/test/app_install.h` gives a test the owner's way to install:

```c
struct ktest_app_env env;
char kapp[FILE_PATH_MAX];
if (!ktest_app_kapp("video.kapp", kapp))   /* not given: say so, pass */
    return;
KCHECK_EQ(ktest_app_setup(&env), 0);      /* a RAM apps folder at /InstalledApps */
KCHECK_EQ(ktest_app_install(kapp), 0);    /* `kondensar install` as root */
/* ... spawn("video", ...) and check it ... */
ktest_app_uninstall("video");
ktest_app_teardown(&env);                 /* everything put back */
```

From Kovalen-apps, `make test-video` runs:

```bash
make -C KOVALEN test-one KTEST=video_app EXTRA_KTESTS=.../video/tests/video_test.c TEST_KAPPS=.../build/video.kapp
```

Without these variables, Kovalen's own `make test` neither builds nor
runs any app test. Kovalen's tests therefore never depend on
Kovalen-apps. Kovalen-apps pins the Kovalen commit it was tested with as
a submodule (`kovalen`).

## 4. What needs a new Kovalen image, and what does not

* **A change inside an app** (its `src/`, `app.conf` or tests) needs a
  new `.kapp`, nothing more. The owner installs it again, as an update.
* **A change to the SDK** needs both. That means musl, the bridge's ABI,
  FFmpeg's version, or the kernel interfaces an app uses. Kovalen changes
  first; Kovalen-apps then moves its submodule to that commit and builds
  the apps again.
