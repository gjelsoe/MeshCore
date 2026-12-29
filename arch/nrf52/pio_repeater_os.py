"""
PlatformIO pre-build extra-script: build nRF52 repeaters with -Os.

The nordicnrf52 platform adds -Ofast. For the envs that build examples/simple_repeater (bridges included) this script
takes it out and sets -Os: a T096 repeater goes from 581,232 to 429,324 bytes (GCC 14.2). Other roles keep -Ofast.

It must run with the `pre:` prefix: the flags are read after it ran. An env's own build_unflags are kept.
"""

Import("env")  # noqa: F821  (injected by PlatformIO/SCons)

if "examples/simple_repeater" in str(env.get("SRC_FILTER", "")):  # noqa: F821
    env.Append(BUILD_FLAGS=["-Os"], BUILD_UNFLAGS=["-Ofast"])  # noqa: F821
    print("nRF52 repeater: built with -Os instead of -Ofast")
