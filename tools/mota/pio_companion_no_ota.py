"""
PlatformIO pre-build extra-script: leave OTA over LoRa out of companion builds (nRF52 and ESP32).

A companion is updated over USB (or Bluetooth on nRF52). It has no text console for `ota`
commands, and an nRF52 companion's ExtraFS leaves the least room for a staged delta. The shared OTA recipes
([esp32_base] / [rak4631_hw] / [rak4631]) are inherited by every role of a board, so this script takes OTA out again for
the envs that build examples/companion_radio: no OTA code, no OTA defines, and (because ENABLE_OTA is gone) no EndF
trailer from pio_endf.py. Other roles are not touched.

Wire it next to pio_endf.py, with the `pre:` prefix (the flags and the source filter are read after it ran):

    extra_scripts =
      ${nrf52_base.extra_scripts}
      pre:tools/mota/pio_companion_no_ota.py
      post:tools/mota/pio_endf.py
"""

Import("env")  # noqa: F821  (injected by PlatformIO/SCons)

if "examples/companion_radio" in str(env.get("SRC_FILTER", "")):  # noqa: F821
    env.Append(  # noqa: F821
        BUILD_UNFLAGS=["-DENABLE_OTA=1", "-DOTA_FLASH_STORE=1", "-DOTA_FOLDER_SERIAL"],
        SRC_FILTER=["-<helpers/ota/>"],
    )
    print("OTA: left out of this companion build (update it over USB)")
