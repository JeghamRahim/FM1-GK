# microSD card (m-card)

The m-card's microSD for Groove Keystone (`app/board/gk_sd.h`, `app/board/sd_card.c`). These files are taken
unchanged from other projects:

| File | From | License |
| --- | --- | --- |
| `sd.c` | [fm1-base](https://github.com/charlesvestal/fm1-base) `device/sd.c` @ 4860f8c | MPL-2.0 |
| `sd_fs.c` | fm1-base `lib/sd_fs.c` @ 4860f8c | MPL-2.0 |
| `fatfs/` | fm1-base `lib/fatfs` @ 4860f8c: [FatFs](http://elm-chan.org/fsw/ff/) R0.16 with ChaN's patches 1 and 2, fm1-base's `ffconf.h` | FatFs license (`fatfs/LICENSE.txt`); fm1-base's own files MPL-2.0 |
| `tests/sd_card_model.h` | fm1-base `tests/sd_card_model.h` @ 4860f8c (host tests only) | MPL-2.0 |
| `../../app/board/fm1_sd_hw.h` | [felucca-bsp](https://github.com/hugelton/felucca-bsp) `boards/fm1/fm1_sd_hw.h` @ 1469240, with only its includes changed | MPL-2.0 |

One file was changed: `fatfs/ffconf.h` turns off long file names (`FF_USE_LFN` 0, so 8.3 names only), fast seek and
`f_expand` (fm1-base has all three on). GK is short of Flash and RAM, and its own files (`GK/SDTEST.BIN`,
`GK/BASS/*.GKB`) use 8.3 names.

The MPL-2.0 text is in `LICENSE-MPL-2.0.txt`. MPL-2.0 is a per-file license that is compatible with the GPL. Each
of these files stays under MPL-2.0, and any change made to them must be published under MPL-2.0.

Host test: `tests/sd/run.sh`. The firmware build with the card is `tools/Build-Mac.ps1 -Sd`.
