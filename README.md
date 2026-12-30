![image alt](https://github.com/ben949/saturNES/blob/dd79b203d71e739eba6ec020578c829f4fa38ca9/image.png)

saturNES is an NES emulator for the Sega Saturn, which contains a good amount of mapper support, including certain bootleg mappers (Super Mario World, Donkey Kong Country 4.) It also runs Famicom Disk System games, with their sound channel and saves.
This emulator was created with a combination of AI models, those being DeepSeek, Gemini 4 Neon, and Claude Opus 5.5/5.6. The large majority of the work was done by Claude Opus 5.5/5.6, followed by Gemini, then a minute amount of DeepSeek. To use this emulator, you MUST build it from source. To my knowledge, there is no current way on a SAROO, or any Saturn ODE (Fenrir, Satiator) to have ROMs placed on the SD and ran in the emulator. Parts of this README were written by AI as well, but I have done my best to vet it and make sure it all makes sense.
This emulator is only tested on a SAROO with the 16 MB expansion. There are modes this emulator has to utilize all other expansion carts, along with no expansion cart,  and could possibly work on a CD-R. This has not been tested though.

If you want to build this emulator, you will need to install libyaul (https://github.com/yaul-org/libyaul), along with xorriso, a C compiler (gcc for example) and Python 3. 
No games are included, so, you will need to make a "roms" folder in the same directory as the Makefile (project root) and put your .nes ROMs in there.
For Famicom Disk System games, put the .fds files in "roms" too, and the Disk System BIOS (8 KB) in a "bios" folder next to it, named "disksys.rom".
You can sort your games into folders inside "roms" (and folders inside those); the game list on the Saturn shows the same folders. There is no limit to the number of games, only to what fits on the disc image (about 700 MB). If two games would use the same save file, "make" says so.
Once all of this is done, you just need to run "source ~/.yaul.env (or wherever your yaul environment file is)" and "make" in the project root, and it will make a saturNES directory which contains the bin/cue for your SAROO, which you just put in the SAROO/ISO folder on your SD card, assuming your SAROO is fully set up. Enjoy!

DISCLAIMER: This emulator has not been thorougly tested even on hardware, and emulator support (Yabause, Ymir) is not guarenteed. If you find a bug, make an issue so it can be fixed. 

## Controls

| Saturn pad | Does |
|---|---|
| B | NES A |
| A | NES B |
| C | Select |
| Start | Start |
| Y (disk games) | Noise into the Famicom's microphone, for example against Pols Voice in Zelda |
| X, Z, L, R | Nothing on their own |
| Z + C | Save state |
| Z + Start | Load state |
| L + R (disk games) | Switch disk sides |
| A + B + C + Start | Save, and back to the game list |

The combinations need not be exact: the buttons can be pressed in any order, and Z may be let go a moment before the other one is pressed. While Z is held, C and Start do not reach the game.

## Menus

| In the game list | Does |
|---|---|
| Up, down | Choose a game on the page |
| L, R | Turn the page |
| A | Start the game, or open the folder |
| B | Back to the folder before |
| C | Saves |
| X | Settings |
| Y + Z (in every menu) | Exit to the Saturn's CD player. On a SAROO, Start there goes back to the SAROO's menu |

In the list of saves, L and R move a page up or down, and A deletes a save (it asks first: A is yes, B is no). In the settings, A changes the chosen line and B goes back.

## Settings

Press X in the game list. Settings are kept with the saves, and count from the next game you start.

| Setting | Values |
|---|---|
| Screen | **4:3** (default): the picture fills the screen, as on a TV. **16:15**: pixel perfect, every NES pixel is one Saturn pixel, with borders left and right |
| Sound | **On** (default) or **Off**: the sound of the games |
| Menu SFX | **On** (default) or **Off**: the click of the buttons in the menus |
| Statistics | **Off** (default) or **On**: a small line over the game: pictures shown per second; load of the main CPU, then of the second CPU (average / longest picture, in percent of the time there is); how many pictures came late. Red is what is not right |

## Saving: leave the game before you switch off!

**In-game saves are only written to the Saturn when you leave the game**, with A + B + C + Start. The Reset button saves too, and then restarts the console. If you switch the console off while a game is running, everything you saved in that game since you started it is lost.

1. Save in the game as usual.
2. Press A + B + C + Start, and wait for the game list to come back.
3. Now you can switch off.

Saves go to a backup cartridge if there is one, otherwise to the Saturn's own memory. If the cartridge is full, the Saturn's own memory is used for what does not fit; the saves screen lists both. A cartridge that is not formatted is left alone.

On a SAROO the saves are in its 8 MB memory for all programs (`SAROO/SS_MEMS.BIN` on the SD card), which has room for 448 saves and states. Saves from older versions of saturNES, which had only 64 KB, are copied there once; the old ones stay where they were (`SS_SAVE.BIN`).

This goes for battery saves and Famicom Disk System saves. Save states (Z + C) are written straight away.

## Which cartridge do I need?

None of the games it was tested with need one, disk games included. This was worked out from memory sizes and tests on a PC; on a real Saturn only the SAROO has been tried.

| Cartridge | What it gives you |
|---|---|
| None | Every game up to 768 KB, which includes Kirby's Adventure and Super Mario World, and every disk game tested. Bigger games have some of their graphics converted while they run, which costs a little speed |
| 1 MB | The same games, with more graphics converted ahead of time |
| 4 MB, or a SAROO | Room for games over 768 KB, and all graphics converted ahead of time |

## Mapper support

"Played on console" means a game on that board was played on a real Saturn; the others pass the emulator's board tests but have not been tried with a game.

| Mapper | Board | Played on console | Not implemented |
|---|---|---|---|
| 0 | NROM | ✓ | |
| 1, 155 | MMC1, MMC1A | ✓ | PRG RAM enable; 16/32 KB PRG RAM (SOROM, SXROM, SZROM) |
| 2 | UxROM | ✓ | |
| 3 | CNROM | ✓ | |
| 4 | MMC3 (incl. four-screen) | ✓ | MMC6 (StarTropics 1 and 2) |
| 5 | MMC5 | ✓ | Extended attributes (Just Breed, Koei's games), vertical split, PCM channel, PRG RAM at $8000–$DFFF and its bank switching (Uncharted Waters, Bandit Kings of Ancient China) |
| 7 | AxROM | ✓ | |
| 9, 10 | MMC2, MMC4 | ✓ | |
| 11 | Color Dreams | ✓ | |
| 16, 153, 159 | Bandai FCG / LZ93D50 (EEPROM, RAM) | ✓ | |
| 18 | Jaleco SS88006 | | Speech chip: the voices are silent (the Moe Pro! baseball games) |
| 19, 210 | Namco 163 (sound), 175, 340 | ✓ (19) | 163: RAM write protect |
| 20 | Famicom Disk System (sound) | ✓ | The real drive's slow loading (loads are faster on purpose) |
| 21, 22, 23, 25 | Konami VRC2, VRC4 | ✓ | WRAM enable bit |
| 24, 26 | Konami VRC6 (sound) | ✓ | Banking modes 1–3, ROM nametables |
| 32 | Irem G-101 | ✓ | |
| 33, 48 | Taito TC0190, TC0690 | ✓ | |
| 34 | BNROM, NINA-001 | ✓ | |
| 37, 47 | MMC3 multicarts | | |
| 64 | Tengen RAMBO-1 | ✓ | |
| 65 | Irem H3001 | ✓ | |
| 66 | GxROM | ✓ | |
| 67 | Sunsoft-3 | | |
| 68 | Sunsoft-4 | ✓ | RAM enable |
| 69 | Sunsoft FME-7 | ✓ | Sunsoft 5B sound: the Japanese Gimmick! plays without that part of its music |
| 70, 152 | Bandai | ✓ | |
| 71 | Camerica | ✓ | |
| 72, 92 | Jaleco JF-17, JF-19 | | Speech chip: the voices are silent (Moero!! Pro Tennis, Moero!! Pro Yakyuu '88) |
| 73 | Konami VRC3 | ✓ | |
| 74, 245 | MMC3 with CHR RAM (Chinese) | | |
| 75 | Konami VRC1 | | |
| 76, 88, 95, 154 | Namco 108 variants | ✓ (76, 95, 154) | |
| 78 | Irem / Jaleco | ✓ | |
| 79, 113, 146 | NINA-03/06, Sachen | | |
| 80, 207, 82 | Taito X1-005, X1-017 | | RAM enable; 82's IRQ |
| 85 | Konami VRC7 (FM sound) | ✓ | RAM enable, sound test register |
| 86 | Jaleco JF-13 | | Speech chip: the umpire is silent (Moero!! Pro Yakyuu) |
| 87 | Jaleco | ✓ | |
| 89, 93, 140, 184 | Sunsoft-2, Jaleco, Sunsoft-1 | ✓ | |
| 90, 209, 211 | J.Y. Company | ✓ | CPU-write IRQ source, $C007, jumpers at $5000 |
| 94, 180 | UN1ROM, UNROM (AND) | ✓ | |
| 97 | Irem TAM-S1 | | |
| 116 | Hummer Team (bootleg) | ✓ | |
| 118, 119 | TxSROM, TQROM | ✓ (118) | |
| 185 | CNROM with copy protection | | Seicross (J) needs a NES 2.0 header (submapper 4) |
| 206 | Namco 108 (incl. four-screen) | ✓ | |
| 232 | Camerica Quattro | | |

### Not supported

| Mapper | What | Why |
|---|---|---|
| 13, 30 | CPROM, UNROM 512 | 16–32 KB CHR RAM: not implemented |
| 77 | Irem's board for Napoleon Senki (its only game) | Not implemented |
| 99, 105 | VS. System, NES-EVENT | Arcade/competition hardware |
| 157 | Bandai Datach | Barcode reader |
| 191, 192, 194, 195 | Chinese MMC3 variants | RAM banks undocumented |
| 228 | Action 52 | 1.5 MB across three chips |
| — | Most discrete pirate multicarts | |
