/* save.h - battery RAM save format (compressed) and save names */
#ifndef SATURNES_SAVE_H
#define SATURNES_SAVE_H
#include <stdint.h>

#define SAVE_RAM_BYTES  0x2000
#define SAVE_MAX_PACKED (SAVE_RAM_BYTES + SAVE_RAM_BYTES / 128 + 16)
#define SAVE_PREFIX     "NES"

/* Backup memory file name for a game: "NES" + up to 6 letters/digits of the
 * name + 2 hex digits of a hash, e.g. "NESZELDAI73". out: 12 bytes. */
void     save_file_name(char *out, const char *game_name);

/* Many games keep copies of ROM data in battery RAM (Zelda keeps its maps
 * there), so the packer can refer to the PRG ROM instead of storing those
 * bytes. Call save_index() once per loaded game (it indexes the ROM), then
 * save_pack()/save_unpack() with the same ROM. */
void     save_index(const uint8_t *rom, uint32_t rom_size);
/* Memory for the packer's tables (4-byte aligned), set once before use. */
#define  SAVE_WORK_BYTES (7 * SAVE_RAM_BYTES + 2 * 16384)
void     save_work(void *mem);
/* Returns the packed length. The first pack after save_index(), or with
 * thorough set, searches the whole ROM (~0.5 s on the Saturn); later ones
 * reuse what it found and take a few milliseconds. */
uint32_t save_pack(const uint8_t *ram, uint8_t *out, int thorough);
/* returns 0 if the data was valid and has been unpacked into ram */
int      save_unpack(const uint8_t *in, uint32_t len, uint8_t *ram);

/* A SAROO keeps a program's saves in 64 KB of its memory (a header, then blocks
 * of 128 bytes; the saves are a chain). Its code follows that chain without
 * end if a link goes back, and one block that belongs to two saves breaks it at
 * the next write. So before its functions are used: a bad link is cut, the
 * saves behind it are found and put back in the chain, and the list of used
 * blocks is made from the saves. mem: where that memory is; anything
 * else there is left alone. Returns 1 if something was put right. */
int      saroo_repair(volatile uint8_t *mem);
/* The same for its 8 MB for all programs (mem: 0x10000 further on): names that lead to no save are
 * taken out, saves that lost their name get it back, the list of used blocks is made anew. work:
 * 2,072 bytes. Returns 1 if something was put right, 0 if not, -1 if it is not there (or the card
 * did not answer). Unless that, first (12 bytes) is a save's name or empty: bup_dir() has to be
 * called with it at once, the firmware's idea of what is loaded is wrong before that. */
int      saroo_repair_mems(volatile uint8_t *mem, uint8_t *work, char *first);
int      saroo_mems_full(volatile uint8_t *mem);   /* no room for another name? */

/* General-purpose packing for save states (LZ77): out needs len + len / 8
 * + 8 bytes; work: 8 KB (2-byte aligned). Unpack returns the unpacked
 * length, or 0 if the data is not valid or would exceed max. */
uint32_t state_pack(const uint8_t *in, uint32_t len, uint8_t *out, void *work);
uint32_t state_unpack(const uint8_t *in, uint32_t len, uint8_t *out, uint32_t max);

#endif
