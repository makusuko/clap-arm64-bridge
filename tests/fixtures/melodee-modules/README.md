# melodee-modules test fixture

Real-plug-in test data for `tests/real-plugins.sh`: the Melodee Modules
CLAP (keremimo/melodee-modules, aarch64) installed through cab-manager
from this local catalog, plus one synth module so the plug-in exposes a
plug-in at all.

## Files

- `catalog.json` -- local cab-manager catalog: the v0.2.0 release zip
  (sha256-pinned) with its real CLAP id `studio.ellic.melodee-modules`.
- `payload-extra/Modules/drone.mmod` -- a Melodee synth module (ABI 3)
  merged into the release zip next to the payload file by
  `tests/real-plugins.sh` before install. The
  plug-in scans the `Modules` folder next to its `.clap` for `.mmod`
  files; the release zip ships none, so without this fixture its factory
  reports 0 plug-ins.
- `drone.c` -- the module's source, `example/drone.c` of
  keremimo/melodee-module-sdk at commit `91fd4ab` ("SDK from Melodee
  82ed658b"), the SDK commit the melodee-modules 0.2.0 plug-in pins.
  Newer SDK commits emit a host table the 0.2.0 plug-in refuses
  ("no ABI 3 descriptor first").
- `LICENSE.MPL-2.0.txt` -- the SDK's license. `drone.c` and the built
  `drone.mmod` are MPL-2.0, Copyright (C) 2026 Kerem Kilic (Ellic
  Studio); the module is built unsigned (`MELODEE_AUTHOR_KEY=` empty).

## Rebuilding drone.mmod

Needs the JieLi pi32v2 toolchain (`sh get_toolchain.sh` in the SDK
checkout) and LLVM clang + ld.lld:

    git clone https://github.com/keremimo/melodee-module-sdk
    cd melodee-module-sdk && git checkout 91fd4ab
    export JIELI_TOOLCHAIN=$HOME/.jieli/toolchain MELODEE_AUTHOR_KEY=
    export NATIVE_CC=clang NATIVE_LD=ld.lld
    python3 mod_build.py example/drone.c -o drone.mmod
    python3 mod_build.py --native drone.mmod --src example/drone.c \
        -o native/drone.mmod
    cp native/drone.mmod <bridge-repo>/tests/fixtures/melodee-modules/payload-extra/Modules/drone.mmod

The build is deterministic: the same SDK commit and inputs reproduce the
committed drone.mmod byte-for-byte.

## Known clap-validator findings (plug-in side, not the bridge)

melodee-modules 0.2.0 fails two validator tests; both reproduce with the
payload loaded directly under qemu-user, no bridge involved:

- `param-default-values`: the plug-in loads the module's factory sound on
  create, so 4 parameters start at the sound's values, not their defaults.
- `process-varying-sample-rates`: the plug-in crashes at 1234.57 Hz. Through
  the bridge the guest crash is contained: the front-end returns
  CLAP_PROCESS_ERROR instead of taking the host down.

`tests/real-plugins.sh` therefore treats validator failures on real
plug-ins as informational.
