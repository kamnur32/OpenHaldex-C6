# OpenHaldex Gen5 edition - OTA releases

Written by the cloud build (`tools/gen5_release.py` on the `gen5` branch); not edited by hand.
The OTA page on the controller reads `Releases/releases.json` and the `V<version>` folders.

`full-flash-0x0.bin` in each folder is the whole flash in one file, for a new board:
flash it at address 0x0 (for example with https://espressif.github.io/esptool-js/).
