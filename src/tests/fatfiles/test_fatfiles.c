/* Host tests for the FAT service file API used by the Pi1MHz builds of
 * MMFS and MMFS2: a slot's own directory (22), directory blocks (21), kept
 * files reopened after a BBC reset (open mode bit 7), set attributes (19)
 * and rename in a slot's directory (12).  Commands are built as the Beeb
 * builds them and go through the real services port; FatFs is real, on a
 * RAM disk.  See run_tests.sh.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "Pi1MHz.h"
#include "services.h"
#include "config.h"
#include "BeebSCSI/fatfs/ff.h"
#include "BeebSCSI/fatfs/diskio.h"
#include "BeebSCSI/filesystem.h"

bool fat_service_file_in_use(const char *host_path);
void fat_service_init(void);

/* ---- platform stubs ---- */
uint32_t filesystemReadFile(const char *f, uint8_t **a, unsigned int m)
{ (void)f; (void)a; (void)m; return 0; }

static Pi1MHz_t pi;
Pi1MHz_t *const Pi1MHz = &pi;
uint32_t Pi1MHz_now_us;

#define SVC_BASE 0xA6u
static callback_func_ptr write_cb[256];
void Pi1MHz_Register_Memory(unsigned int access, unsigned int addr, callback_func_ptr fn)
{ if (access == WRITE_FRED) write_cb[addr & 0xff] = fn; }
static func_ptr poll_cb;
void Pi1MHz_Register_Poll(func_ptr fn, const char *name) { (void)name; poll_cb = fn; }
void Pi1MHz_MemoryWrite(uint32_t addr, uint8_t data)  { pi.Memory[addr & 0x1ff] = data; }
void Pi1MHz_MemoryWrite16(uint32_t addr, uint32_t data)
{ pi.Memory[addr & 0x1ff] = (uint8_t)data; pi.Memory[(addr + 1u) & 0x1ff] = (uint8_t)(data >> 8); }
void Pi1MHz_nIRQ_ASSERT(uint8_t src) { (void)src; }
void Pi1MHz_nIRQ_CLEAR(uint8_t src) { (void)src; }

static bool on_usb;                       /* the storage decided at a reset */
const char *filesystemStorageRoot(void) { return on_usb ? "1:" : ""; }
bool filesystemStorageOnUsb(void) { return on_usb; }
bool filesystemStorageOnSmb(void) { return false; }
bool filesystemStorageOffCard(void) { return on_usb; }
static const char *folder = "";           /* beeb_folder, as filesystem.c read it */
static uint8_t folder_gen;
const char *filesystemStorageFolder(void) { return folder; }
uint8_t filesystemStorageFolderGen(void) { return folder_gen; }
bool filesystemMount(void) { return true; }
bool filesystemDismount(void) { return true; }
static bool (*eject_cb)(void);
void filesystemRegisterEject(bool (*eject)(void), void (*inserted)(void)) { eject_cb = eject; (void)inserted; }
static void (*remount_cb)(void);
void filesystemRegisterRemount(void (*closing)(void)) { remount_cb = closing; }
bool filesystemHostPathBusy(const char *path) { (void)path; return false; }
bool M5000_recording_path_busy(const char *path) { (void)path; return false; }
bool fujibus_service_path_busy(const char *path) { (void)path; return false; }
bool webserver_sd_space_now(uint64_t *t, uint64_t *f) { *t = 0; *f = 0; return false; }
unsigned char disk_type(void) { return 0; }

/* ---- RAM disk: drive 0 only ---- */
#define DISK_SECTORS (64u * 1024u * 2u)          /* 64 MB */
static uint8_t *disk;
DSTATUS disk_initialize(BYTE pdrv) { return pdrv ? STA_NOINIT : 0; }
DSTATUS disk_status(BYTE pdrv) { return pdrv ? STA_NOINIT : 0; }
DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
   if (pdrv || sector + count > DISK_SECTORS) return RES_PARERR;
   memcpy(buff, disk + (size_t)sector * 512u, (size_t)count * 512u);
   return RES_OK;
}
DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
   if (pdrv || sector + count > DISK_SECTORS) return RES_PARERR;
   memcpy(disk + (size_t)sector * 512u, buff, (size_t)count * 512u);
   return RES_OK;
}
DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
   switch (cmd) {
   case CTRL_SYNC:        return RES_OK;
   case GET_SECTOR_COUNT: *(LBA_t *)buff = DISK_SECTORS; return RES_OK;
   case GET_SECTOR_SIZE:  *(WORD *)buff = 512; return RES_OK;
   case GET_BLOCK_SIZE:   *(DWORD *)buff = 1; return RES_OK;
   default:               return RES_PARERR;
   }
}

/* ---- the Beeb's side: command blocks in the top JIM pages ---- */
#define BUF 0x10000u                     /* a 512-byte buffer in disc RAM */
static uint32_t cp_of(uint8_t slot) { return DISC_RAM_BASE | 0xFF0000u | ((uint32_t)(0xF0u + slot) << 8); }
static uint8_t *blk(uint8_t slot) { return &Pi1MHz->JIM_ram[cp_of(slot)]; }
static uint8_t go(uint8_t slot)
{
   write_cb[SVC_BASE + 4](TEST_GPIO(SVC_BASE + 4, 0xF0u + slot));
   poll_cb();
   return pi.Memory[SVC_BASE + 4];
}
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static uint8_t f_open_cmd(uint8_t slot, const char *name, uint8_t mode)
{
   memset(blk(slot), 0, 256);
   blk(slot)[0] = 2; blk(slot)[2] = mode;
   strcpy((char *)blk(slot) + 3, name);
   return go(slot);
}
static uint8_t f_close_cmd(uint8_t slot) { memset(blk(slot), 0, 16); blk(slot)[0] = 3; return go(slot); }
static uint8_t rw_cmd(uint8_t slot, uint8_t cmd, uint32_t offset, uint32_t len)
{
   memset(blk(slot), 0, 16);
   put32(blk(slot), (len << 8) | cmd);
   put32(blk(slot) + 4, BUF);
   put32(blk(slot) + 8, offset);
   return go(slot);
}
static uint8_t slot_chdir(uint8_t slot, const char *name)
{ memset(blk(slot), 0, 256); blk(slot)[0] = 22; strcpy((char *)blk(slot) + 1, name); return go(slot); }
static uint8_t dir_block(uint8_t slot, uint32_t n)
{ memset(blk(slot), 0, 16); blk(slot)[0] = 21; put32(blk(slot) + 4, BUF); put32(blk(slot) + 8, n); return go(slot); }
static uint8_t set_attr(uint8_t slot, const char *name, uint8_t mask, uint8_t val)
{ memset(blk(slot), 0, 256); blk(slot)[0] = 19; blk(slot)[1] = mask; blk(slot)[2] = val; strcpy((char *)blk(slot) + 3, name); return go(slot); }
static uint8_t rename_cmd(uint8_t slot, const char *a, const char *b)
{
   memset(blk(slot), 0, 256); blk(slot)[0] = 12;
   strcpy((char *)blk(slot) + 1, a);
   strcpy((char *)blk(slot) + 2 + strlen(a), b);
   return go(slot);
}
static uint8_t shared_chdir(const char *name)
{ memset(blk(3), 0, 256); blk(3)[0] = 11; strcpy((char *)blk(3) + 1, name); return go(3); }
static unsigned int boot_id(uint8_t slot)
{ memset(blk(slot), 0, 16); blk(slot)[0] = 20; go(slot); return (unsigned int)(blk(slot)[1] | (blk(slot)[2] << 8)); }
static uint8_t *buf(void) { return &Pi1MHz->JIM_ram[DISC_RAM_BASE + BUF]; }

/* entry k of the last directory block, as "NAME    EXT" + attrs */
static const uint8_t *ent(int k) { return buf() + 32 * k; }
static int ent_is(int k, const char *name11) { return memcmp(ent(k), name11, 11) == 0; }
static uint32_t ent_id(int k) { const uint8_t *e = ent(k); return e[26] | (e[27] << 8) | ((uint32_t)e[20] << 16); }

static int checks, fails;
static void ok(int cond, const char *what)
{
   checks++;
   if (!cond) { fails++; printf("  FAIL: %s\n", what); }
   else         printf("  ok: %s\n", what);
}

static void make_file(const char *path, uint32_t size, uint8_t seed)
{
   FIL f; UINT bw;
   static uint8_t data[65536];
   for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 7u + seed);
   assert(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
   for (uint32_t done = 0; done < size; done += bw) {
      UINT n = size - done > sizeof data ? (UINT)sizeof data : (UINT)(size - done);
      assert(f_write(&f, data, n, &bw) == FR_OK && bw == n);
   }
   f_close(&f);
}
static int data_ok(uint32_t offset, uint32_t len, uint8_t seed)
{
   for (uint32_t i = 0; i < len; i++)
      if (buf()[i] != (uint8_t)(((offset + i) % 65536u) * 7u + seed)) return 0;
   return 1;
}

static void format(BYTE fmt)
{
   static FATFS fs;
   static uint8_t work[FF_MAX_SS * 4];
   const MKFS_PARM opt = { fmt, 0, 0, 0, 0 };
   memset(disk, 0, (size_t)DISK_SECTORS * 512u);
   f_mount(NULL, "", 0);
   assert(f_mkfs("", &opt, work, sizeof work) == FR_OK);
   assert(f_mount(&fs, "", 1) == FR_OK);
}

/* a BBC reset, as the firmware runs it: the remount hook, then init again */
static void bbc_reset(void)
{
   if (remount_cb) remount_cb();
   fat_service_init();
}

void fat_service_wild_leaves(const char *dir, const char *const *pats, unsigned int n,
                             char *leaf, size_t size);

/* Wildcard opens (mode bit 0x40), as the ROM loaders send them: helper 10
   opens "Pi1MHz/ROM10*.rom".  Each file has its own data seed, so the
   first sector read shows which file was opened. */
static int opens(uint8_t slot, const char *name, uint8_t seed)
{
   int r = f_open_cmd(slot, name, 0x40 | FA_READ) == FR_OK &&
           rw_cmd(slot, 4, 0, 512) == FR_OK && data_ok(0, 512, seed);
   f_close_cmd(slot);
   return r;
}
static void wild_tests(void)
{
   shared_chdir("/");
   assert(f_mkdir("/Pi1MHz") == FR_OK);
   make_file("/Pi1MHz/ROM10.rom", 16384, 20);
   make_file("/Pi1MHz/ROM10-b.rom", 16384, 21);
   make_file("/Pi1MHz/rom10-A.ROM", 16384, 22);
   make_file("/Pi1MHz/ROM11-Elite.rom", 16384, 23);
   make_file("/Pi1MHz/ROM120.rom", 16384, 24);
   assert(f_mkdir("/Pi1MHz/ROM11-0dir.rom") == FR_OK);
   make_file("/Pi1MHz/ROM14.bin", 16384, 25);

   ok(opens(5, "Pi1MHz/ROM10*.rom", 20), "ROM10.rom itself wins over ROM10-a and -b");
   ok(f_unlink("/Pi1MHz/ROM10.rom") == FR_OK, "(ROM10.rom deleted)");
   ok(opens(5, "Pi1MHz/ROM10*.rom", 22), "then the lowest, case ignored: rom10-A.ROM");
   ok(opens(5, "/Pi1MHz/ROM11*.rom", 23), "a directory that matches is passed over");
   ok(opens(5, "Pi1MHz/ROM12*.rom", 24), "ROM12* matches ROM120.rom");
   ok(opens(5, "Pi1MHz/*elite*", 23), "'*' anywhere in the last part, more than one");
   ok(f_open_cmd(5, "Pi1MHz/ROM13*.rom", 0x41) == FR_NO_FILE, "no match: FR_NO_FILE (the loader's \"No ROM\")");
   ok(f_open_cmd(5, "Pi1MHz/ROM14*.rom", 0x41) == FR_NO_FILE, "the extension still has to match");
   ok(f_open_cmd(5, "Pi1MHz/ROM10*.rom", FA_READ) == FR_INVALID_NAME,
      "without the bit a '*' is a bad name, as before");
   ok(f_open_cmd(5, "Pi1MHz/ROM10-b.rom", 0x41) == FR_OK && rw_cmd(5, 4, 0, 512) == FR_OK &&
      data_ok(0, 512, 21), "the bit with no '*': the name as it is");
   f_close_cmd(5);
   ok(f_open_cmd(5, "Pi*/ROM10-b.rom", 0x41) == FR_INVALID_NAME, "a '*' before the last '/' is refused");
   ok(f_open_cmd(5, "Pi1MHz/ROM1*.rom", 0x40 | FA_WRITE) == FR_INVALID_PARAMETER, "not for writing");
   ok(f_open_cmd(5, "Pi1MHz/ROM1*.rom", 0xC0 | FA_READ) == FR_INVALID_PARAMETER, "not kept");
   ok(f_open_cmd(5, "Pi1MHz/ROM10*.rom", 0x41) == FR_OK &&
      fat_service_file_in_use("/Pi1MHz/rom10-A.ROM"), "recorded under the file it opened");
   f_close_cmd(5);
   /* review 2026-11-10: the refusal came after the slot's record was dropped,
      with the file still open and writable */
   ok(f_open_cmd(5, "Pi1MHz/ROM14.bin", FA_READ | FA_WRITE) == FR_OK &&
      f_open_cmd(5, "Pi1MHz/ROM1*.rom", 0x40 | FA_WRITE) == FR_INVALID_PARAMETER &&
      fat_service_file_in_use("/Pi1MHz/ROM14.bin"),
      "a refused wildcard open leaves the slot's open file recorded as in use");
   f_close_cmd(5);
   ok(!fat_service_file_in_use("/Pi1MHz/ROM14.bin"), "(and closing it releases it)");
   ok(shared_chdir("/Pi1MHz") == FR_OK && opens(5, "ROM11*.rom", 23), "relative to the current directory");
   shared_chdir("/");
   ok(slot_chdir(9, "/Pi1MHz") == FR_OK && opens(9, "ROM10*.rom", 22), "in a slot's own directory");
   {
      /* the help screen's six, in one pass: the loaders' own choices */
      static const char *const pats[6] = { "ROM10*.rom", "ROM11*.rom", "ROM12*.rom",
                                           "ROM13*.rom", "ROM14*.rom", "ROM15*.rom" };
      char leaf[6][12];
      fat_service_wild_leaves("Pi1MHz/", pats, 6u, leaf[0], sizeof leaf[0]);
      ok(strcmp(leaf[0], "rom10-A.ROM") == 0, "the help screen's name is the loader's choice");
      ok(strcmp(leaf[1], "ROM11-Elite") == 0, "a long name is cut to fit, after it is chosen");
      ok(strcmp(leaf[2], "ROM120.rom") == 0 && leaf[3][0] == '\0' && leaf[4][0] == '\0' &&
         leaf[5][0] == '\0', "...and none for an empty slot");
      fat_service_wild_leaves("NoSuchDir/", pats, 6u, leaf[0], sizeof leaf[0]);
      ok(leaf[0][0] == '\0' && leaf[2][0] == '\0', "a folder that is not there: none");
   }
}

int main(void)
{
   pi.JIM_ram = calloc(1, 32u * 1024u * 1024u);
   pi.JIM_ram_size = 2;                       /* DISC_RAM_BASE == 0 */
   disk = calloc(DISK_SECTORS, 512u);
   assert(pi.JIM_ram && disk);
   services_emulator_init(0, SVC_BASE);
   fat_service_init();

   puts("== FAT32 volume ==");
   format(FM_FAT32);
   assert(f_mkdir("/GAMES") == FR_OK);
   make_file("/GAMES/Elite.ssd", 102400, 1);
   make_file("/GAMES/Revs (Acornsoft).dsd", 204800, 2);
   make_file("/.hidden", 10, 3);
   make_file("/BEEB.MMB", 8192, 4);

   puts("-- this boot's id (20)");
   {
      Pi1MHz_now_us = 0x12345678u;
      memset(blk(11), 0, 16); blk(11)[0] = 20;
      go(11);
      unsigned int id = (unsigned int)(blk(11)[1] | (blk(11)[2] << 8));
      ok(id != 0u, "a nonzero id at +1,+2 (an older Pi leaves the zeros)");
      Pi1MHz_now_us = 0x9ABCDEF0u;
      bbc_reset();
      memset(blk(11), 0, 16); blk(11)[0] = 20;
      go(11);
      ok((unsigned int)(blk(11)[1] | (blk(11)[2] << 8)) == id, "the same after a BBC reset, time gone by");
   }

   puts("-- a slot's own directory (22)");
   ok(slot_chdir(11, "") == FR_OK, "slot 11: \"\" is the root");
   ok(slot_chdir(11, "GAMES.") == FR_OK, "\"GAMES.\" (MMFS2: no extension) is GAMES");
   ok(slot_chdir(11, "...") == FR_OK && dir_block(11, 0) == FR_OK && ent_is(0, "GAMES      "),
      "\"...\" is \"..\": back at the root");
   ok(slot_chdir(11, "GAMES") == FR_OK, "slot 11: GAMES again");
   ok(slot_chdir(11, "NOPE") == FR_NO_PATH, "a missing directory is refused");
   ok(slot_chdir(11, "Elite.ssd") == FR_NO_PATH, "a file is not a directory");
   ok(dir_block(11, 0) == FR_OK && ent_is(2, "ELITE   SSD"), "...and the slot stays in GAMES");
   ok(shared_chdir("/") == FR_OK, "the shared directory moves (SD explorer)");
   ok(dir_block(11, 0) == FR_OK && ent_is(2, "ELITE   SSD"), "slot 11's directory does not");

   puts("-- directory blocks (21)");
   dir_block(11, 0);
   ok(ent_is(0, ".          ") && (ent(0)[11] & AM_DIR), "subdirectory: \".\" first");
   ok(ent_is(1, "..         ") && ent_id(1) == 0u, "\"..\" next, cluster 0 = the root");
   ok(ent_is(2, "ELITE   SSD") && ent(2)[28] == 0x00 && ent(2)[29] == 0x90 && ent(2)[30] == 0x01,
      "Elite.ssd as its short name, size 102400");
   ok(memcmp(ent(3), "REVS(A~1DSD", 11) == 0, "a long name: FatFs's own short name");
   ok(ent_id(2) != 0u && ent_id(2) < 0x100000u && ent_id(2) != ent_id(3),
      "nonzero 20-bit ids, distinct");
   ok(ent(4)[0] == 0, "then the end of the directory");
   ok(dir_block(11, 1) == FR_OK && ent(0)[0] == 0, "block 1 of a short directory is empty");
   slot_chdir(11, "..");
   dir_block(11, 0);
   {
      int games = 0, hidden = 0, mmb = 0, dots = 0;
      for (int k = 0; k < 16 && ent(k)[0]; k++) {
         if (ent_is(k, "GAMES      ") && (ent(k)[11] & AM_DIR)) games = 1;
         if (ent(k)[0] == '.') dots++;
         if (memcmp(ent(k), "HIDDEN", 6) == 0) hidden = 1;
         if (ent_is(k, "BEEB    MMB")) mmb = 1;
      }
      ok(games && mmb && !dots && !hidden, "root: no \".\"/\"..\", dot-files left out");
   }

   puts("-- kept files (open mode bit 7) and a BBC reset");
   slot_chdir(11, "GAMES");
   ok(f_open_cmd(11, "ELITE.SSD", 0x80 | FA_READ | FA_WRITE) == FR_OK, "open by 8.3 name, kept");
   ok(fat_service_file_in_use("/GAMES/Elite.ssd"), "in use: WebDAV/MTP may not overwrite it");
   ok(rw_cmd(11, 4, 1000, 512) == FR_OK && data_ok(1000, 512, 1), "seek+read");
   bbc_reset();
   ok(!fat_service_file_in_use("/GAMES/Elite.ssd"), "the reset closed it: protection released");
   ok(dir_block(11, 0) == FR_OK && ent_is(2, "ELITE   SSD"), "the slot's directory survives the reset");
   ok(rw_cmd(11, 4, 51200, 512) == FR_OK && data_ok(51200, 512, 1), "next read reopens it");
   ok(fat_service_file_in_use("/GAMES/Elite.ssd"), "...and protects it again");
   memset(buf(), 0xA5, 512);
   bbc_reset();
   ok(rw_cmd(11, 5, 0, 512) == FR_OK, "a write after a reset reopens it too");
   {
      FIL f; UINT br; uint8_t b[4];
      bbc_reset();                             /* close, so FatFs sees it */
      f_open(&f, "/GAMES/Elite.ssd", FA_READ); f_read(&f, b, 4, &br); f_close(&f);
      ok(b[0] == 0xA5 && b[3] == 0xA5, "...and the data reached the file");
   }
   ok(f_unlink("/GAMES/Elite.ssd") == FR_OK, "(the file deleted under a reset)");
   ok(rw_cmd(11, 4, 0, 512) == FR_NO_FILE, "the read fails: never another file's data");
   make_file("/GAMES/Elite.ssd", 102400, 9);
   ok(rw_cmd(11, 4, 0, 512) == FR_OK && data_ok(0, 512, 9), "a new file of that name is reopened");
   memset(buf(), 0x5A, 512);
   ok(rw_cmd(11, 4, 102400 - 100, 512) == 20 && data_ok(102400 - 100, 100, 9) &&
      buf()[100] == 0 && buf()[511] == 0, "a read past the end: short (20), the rest zeros");
   bbc_reset();
   ok(f_close_cmd(11) == FR_OK, "closing a kept file a reset closed: OK");
   ok(rw_cmd(11, 4, 0, 512) == FR_INVALID_OBJECT, "...and then it is forgotten");
   ok(f_open_cmd(11, "ELITE.SSD", FA_READ) == FR_OK, "open without bit 7");
   bbc_reset();
   ok(rw_cmd(11, 4, 0, 512) == FR_INVALID_OBJECT, "is not kept over a reset");

   puts("-- set attributes (19), rename (12)");
   ok(set_attr(11, "ELITE.SSD", AM_RDO, AM_RDO) == FR_OK, "lock");
   dir_block(11, 0);
   ok(ent_is(2, "ELITE   SSD") && (ent(2)[11] & AM_RDO), "read-only in the directory block");
   ok(set_attr(11, "ELITE.SSD", AM_RDO, 0) == FR_OK, "unlock");
   dir_block(11, 0);
   ok(!(ent(2)[11] & AM_RDO), "read-only cleared");
   ok(set_attr(11, "ELITE.SSD", AM_DIR, AM_DIR) == FR_OK, "the directory bit cannot be set");
   dir_block(11, 0);
   ok(!(ent(2)[11] & AM_DIR), "...it is masked off");
   ok(rename_cmd(11, "ELITE.SSD", "ELITE2.SSD") == FR_OK, "rename in the slot's directory");
   {
      FILINFO fi;
      ok(f_stat("/GAMES/ELITE2.SSD", &fi) == FR_OK && f_stat("/GAMES/Elite.ssd", &fi) == FR_NO_FILE,
         "...where the slot is, not the shared directory");
   }

   puts("-- clients without slot directories are unchanged");
   ok(shared_chdir("/GAMES") == FR_OK, "shared chdir");
   ok(f_open_cmd(5, "ELITE2.SSD", FA_READ) == FR_OK, "a relative open on slot 5 uses it");
   ok(fat_service_file_in_use("/GAMES/ELITE2.SSD"), "recorded joined to the shared directory");
   f_close_cmd(5);
   ok(f_open_cmd(14, "/BEEB.MMB", 0x80 | FA_READ | FA_WRITE) == FR_OK, "MMFS: /BEEB.MMB kept on slot 14");
   bbc_reset();
   ok(rw_cmd(14, 4, 512, 512) == FR_OK && data_ok(512, 512, 4), "reopened after a reset");
   f_close_cmd(14);

   puts("-- a kept file locked, renamed, on other storage; an eject");
   ok(f_open_cmd(11, "ELITE2.SSD", 0x80 | FA_READ | FA_WRITE) == FR_OK, "kept read-write");
   ok(set_attr(11, "ELITE2.SSD", AM_RDO, AM_RDO) == FR_OK, "then locked");
   bbc_reset();
   ok(rw_cmd(11, 4, 0, 512) == FR_OK && data_ok(0, 512, 9), "a reset reopens it, read only");
   ok(rw_cmd(11, 5, 0, 512) == FR_DENIED, "...where a write is refused");
   ok(set_attr(11, "ELITE2.SSD", AM_RDO, 0) == FR_OK, "unlocked");
   on_usb = true;
   bbc_reset();
   ok(rw_cmd(11, 4, 0, 512) == FR_NO_FILE, "the storage changed (USB): not reopened there");
   on_usb = false;
   ok(rw_cmd(11, 4, 0, 512) == FR_OK, "back on the card: reopened");
   ok(rename_cmd(11, "ELITE2.SSD", "ELITE3.SSD") == FR_OK, "renamed while kept");
   ok(fat_service_file_in_use("/GAMES/ELITE3.SSD"), "the interlock follows the new name");
   bbc_reset();
   ok(rw_cmd(11, 4, 512, 512) == FR_OK && data_ok(512, 512, 9), "a reset reopens it by the new name");
   ok(slot_chdir(12, "") == FR_OK && rename_cmd(12, "GAMES", "GAMES2") == FR_OK,
      "its directory renamed by another slot");
   bbc_reset();
   ok(rw_cmd(11, 4, 0, 512) == FR_OK && data_ok(0, 512, 9), "...is followed: still reopened");
   ok(dir_block(11, 0) == FR_OK && ent_is(2, "ELITE3  SSD"), "...and the slot is in GAMES2");
   ok(rename_cmd(12, "GAMES2", "GAMES") == FR_OK, "(and back)");
   ok(f_rename("/GAMES", "/GAMES2") == FR_OK, "(the directory renamed by the host - not followed)");
   bbc_reset();
   { uint8_t r = rw_cmd(11, 4, 0, 512);
     ok(r == FR_NO_PATH || r == FR_NO_FILE, "...so the reopen fails cleanly");
     if (r != FR_NO_PATH && r != FR_NO_FILE) printf("    got %u\n", r); }
   ok(f_rename("/GAMES2", "/GAMES") == FR_OK, "(and back)");
   {
      unsigned int id = boot_id(12);
      ok(eject_cb && eject_cb(), "an eject");
      ok(rw_cmd(11, 4, 0, 512) == FR_INVALID_OBJECT, "...forgets the kept file");
      unsigned int id2 = boot_id(12);
      ok(id2 != id && id2 != 0u, "...and changes the boot id");
      ok(slot_chdir(11, "GAMES") == FR_OK && dir_block(11, 0) == FR_OK && ent_is(2, "ELITE3  SSD"),
         "the slot starts again from the root");
   }

   puts("== exFAT volume (no short names) ==");
   format(FM_EXFAT);
   make_file("/Revs (Acornsoft).dsd", 204800, 5);
   make_file("/ELITE.SSD", 102400, 6);
   make_file("/a very long name indeed.ssd", 1000, 7);
   bbc_reset();
   ok(slot_chdir(11, "/") == FR_OK && dir_block(11, 0) == FR_OK, "list the root");
   {
      char revs[12] = { 0 }, longn[12] = { 0 };
      int elite = 0;
      for (int k = 0; k < 16 && ent(k)[0]; k++) {
         if (ent_is(k, "ELITE   SSD")) elite = 1;
         if (memcmp(ent(k), "REVS~", 5) == 0 && memcmp(ent(k) + 8, "DSD", 3) == 0) memcpy(revs, ent(k), 11);
         if (memcmp(ent(k), "AVER~", 5) == 0) memcpy(longn, ent(k), 11);
      }
      ok(elite, "a valid 8.3 name is kept as it is");
      ok(revs[0] != 0, "a long name: first four, '~' and a hash");
      ok(longn[0] != 0, "...spaces left out");
      if (revs[0]) {
         char name[13];
         int n = 0;
         for (int i = 0; i < 8 && revs[i] != ' '; i++) name[n++] = revs[i];
         name[n++] = '.';
         for (int i = 8; i < 11 && revs[i] != ' '; i++) name[n++] = revs[i];
         name[n] = '\0';
         ok(f_open_cmd(11, name, 0x80 | FA_READ) == FR_OK, "it opens by that made-up name");
         ok(rw_cmd(11, 4, 102400, 512) == FR_OK && data_ok(102400, 512, 5), "...the right file");
         ok(fat_service_file_in_use("/Revs (Acornsoft).dsd"), "recorded under its real name");
         bbc_reset();
         ok(rw_cmd(11, 4, 0, 512) == FR_OK && data_ok(0, 512, 5), "and reopened after a reset");
         ok(set_attr(11, name, AM_RDO, AM_RDO) == FR_OK, "set attributes by the made-up name");
      }
   }

   puts("-- a slot opened again without a close (an error path that skipped it)");
   {
      FILINFO fi;
      shared_chdir("/");
      ok(f_open_cmd(7, "TAIL.TXT", FA_WRITE | FA_CREATE_ALWAYS) == FR_OK, "slot 7 opened for write");
      memset(buf(), 0x5A, 100);
      ok(rw_cmd(7, 5, 0, 100) == FR_OK, "100 bytes written (less than a sector: still in the FIL's buffer)");
      ok(f_open_cmd(7, "TAIL2.TXT", FA_WRITE | FA_CREATE_ALWAYS) == FR_OK, "slot 7 opened again, on another file, with no close");
      ok(f_stat("/TAIL.TXT", &fi) == FR_OK && fi.fsize == 100u,
         "the first file was closed first: its 100 bytes and its size are on the card");
      f_close_cmd(7);
   }

   puts("== wildcard opens (open mode bit 6), exFAT ==");
   wild_tests();
   puts("== wildcard opens, FAT32 ==");
   format(FM_FAT32);
   bbc_reset();
   wild_tests();

   puts("== config_private=1 (review 2026-11-24) ==");
   {
      static char cfg[] = "config_private=1\n";
      FILINFO fi;
      (void)f_mkdir("/Pi1MHz");
      make_file("/Pi1MHz/Pi1MHz.cfg", 300, 9);
      make_file("/Pi1MHz/WiFi.profile", 100, 8);
      make_file("/Pi1MHz/ROM10.rom", 16384, 7);
      (void)f_mkdir("/OTHER");
      bbc_reset();
      shared_chdir("/");
      ok(f_open_cmd(4, "/Pi1MHz/Pi1MHz.cfg", FA_READ) == FR_OK, "before: the Beeb opens Pi1MHz.cfg");
      f_close_cmd(4);
      config_parse(cfg, sizeof cfg - 1u);
      static const char *const hidden[] = {
         "/Pi1MHz/Pi1MHz.cfg", "/PI1MHZ/PI1MHZ.CFG", "/Pi1MHz/Pi1MHz.cfg/",
         "/Pi1MHz/Pi1MHz.cfg\\", "/Pi1MHz/Pi1MHz.cfg....................",
         "/Pi1MHz/Pi1MHz.cfg       ", "/OTHER/../Pi1MHz/Pi1MHz.cfg",
         "/Pi1MHz/WiFi.profile", "/Pi1MHz/WIFI~1.PRO", "0:/Pi1MHz/Pi1MHz.cfg",
      };
      for (size_t i = 0; i < sizeof hidden / sizeof hidden[0]; i++) {
         char what[96];
         snprintf(what, sizeof what, "hidden: %s", hidden[i]);
         uint8_t r = f_open_cmd(4, hidden[i], FA_READ);
         ok(r != FR_OK, what);
         if (r == FR_OK) f_close_cmd(4);
      }
      ok(f_open_cmd(4, "/Pi1MHz/Pi1MHz.cfg", FA_WRITE | FA_CREATE_ALWAYS) != FR_OK, "hidden: no replacing it");
      ok(f_stat("/Pi1MHz/Pi1MHz.cfg", &fi) == FR_OK && fi.fsize == 300u, "...and it is untouched");
      shared_chdir("/Pi1MHz");
      ok(f_open_cmd(4, "Pi1MHz.cfg", FA_READ) != FR_OK, "hidden: relative, in /Pi1MHz");
      ok(f_open_cmd(4, "0:Pi1MHz.cfg", FA_READ) != FR_OK, "hidden: \"0:\" relative");
      ok(f_open_cmd(4, "ROM10.rom", FA_READ) == FR_OK, "visible: ROM10.rom beside it");
      f_close_cmd(4);
      shared_chdir("/");
      ok(rename_cmd(4, "/Pi1MHz", "/X") != FR_OK && f_stat("/Pi1MHz/Pi1MHz.cfg", &fi) == FR_OK,
         "no renaming /Pi1MHz");
      ok(rename_cmd(4, "/Pi1MHz/Pi1MHz.cfg", "/Pi1MHz/a.txt") != FR_OK && f_stat("/Pi1MHz/a.txt", &fi) != FR_OK,
         "no renaming Pi1MHz.cfg itself");
      (void)f_mkdir("/OTHER");
      ok(rename_cmd(4, "/OTHER", "/OTHER2") == FR_OK && rename_cmd(4, "/OTHER2", "/OTHER") == FR_OK,
         "other folders still rename");
      memset(blk(4), 0, 16);
      blk(4)[0] = 0; blk(4)[1] = 0;
      put32(blk(4) + 4, BUF); put32(blk(4) + 8, 0); put32(blk(4) + 12, 1);
      ok(go(4) == RES_NOTRDY, "no raw sector reads of the card");
      memset(blk(4), 0, 16);
      blk(4)[0] = 1; blk(4)[1] = 0;
      put32(blk(4) + 4, BUF); put32(blk(4) + 8, 0); put32(blk(4) + 12, 1);
      ok(go(4) == RES_NOTRDY, "no raw sector writes to the card");
      /* the listing: fopendir + readdir */
      memset(blk(4), 0, 256); blk(4)[0] = 7; strcpy((char *)blk(4) + 1, "/Pi1MHz");
      ok(go(4) == FR_OK, "list /Pi1MHz");
      bool saw_cfg = false, saw_wifi = false, saw_rom = false;
      for (int k = 0; k < 64; k++) {
         memset(blk(4), 0, 8); blk(4)[0] = 9;
         if (go(4) != FR_OK) break;
         const char *nm = (const char *)blk(4) + 4;
         if (strcasecmp(nm, "Pi1MHz.cfg") == 0) saw_cfg = true;
         if (strcasecmp(nm, "WiFi.profile") == 0) saw_wifi = true;
         if (strcasecmp(nm, "ROM10.rom") == 0) saw_rom = true;
      }
      memset(blk(4), 0, 8); blk(4)[0] = 8; go(4);
      ok(!saw_cfg && !saw_wifi && saw_rom, "the listing skips Pi1MHz.cfg and WiFi.profile, keeps ROM10.rom");
   }

   puts("-- beeb_folder: the Beeb's root is a folder on the card");
   {
      FILINFO fi;
      char cwd[64];
      (void)f_mkdir("/Pi1MHz");
      assert(f_mkdir("/ROOTF") == FR_OK && f_mkdir("/ROOTF/GAMES") == FR_OK);
      make_file("/ROOTF/BEEB.MMB", 8192, 5);
      make_file("/ROOTF/GAMES/Elite.ssd", 4096, 6);
      make_file("/Pi1MHz/ROMF.rom", 512, 7);
      make_file("/BEEB.MMB", 8192, 4);          /* the card root's: never the Beeb's now */
      shared_chdir("/");
      folder = "/ROOTF"; folder_gen++;
      bbc_reset();
#define CWD() (memset(blk(4), 0, 16), blk(4)[0] = 18, put32(blk(4) + 4, BUF), go(4) == FR_OK \
               ? (snprintf(cwd, sizeof cwd, "%s", (const char *)buf()), cwd) : "?")
      ok(opens(4, "/BEEB.MMB", 5), "\"/BEEB.MMB\" is the folder's, not the card root's");
      ok(opens(4, "BEEB.MMB", 5), "...and relative, from the folder");
      ok(strcmp(CWD(), "/") == 0, "the Beeb's directory is \"/\": the folder never shows");
      ok(shared_chdir("GAMES") == FR_OK && strcmp(CWD(), "/GAMES") == 0, "*DIR GAMES: \"/GAMES\"");
      ok(f_open_cmd(4, "Elite.ssd", FA_READ) == FR_OK && rw_cmd(4, 4, 0, 512) == FR_OK && data_ok(0, 512, 6),
         "a relative name in it");
      ok(fat_service_file_in_use("/ROOTF/GAMES/Elite.ssd"), "the interlock has the card path, folder and all");
      ok(!fat_service_file_in_use("/GAMES/Elite.ssd"), "...not the same name at the card's root");
      ok(fat_service_file_in_use("/ROOTF"), "...and the folder holding it is busy");
      f_close_cmd(4);
      ok(shared_chdir("..") == FR_OK && shared_chdir("..") == FR_OK && strcmp(CWD(), "/") == 0,
         "\"..\" stops at the folder");
      ok(opens(4, "BEEB.MMB", 5), "...and the folder's BEEB.MMB is still the one");
      ok(opens(4, "/../BEEB.MMB", 5), "\"/../BEEB.MMB\" is the folder's too");
      ok(f_open_cmd(4, "/../GAMES/Elite.ssd", FA_READ) == FR_OK &&
         fat_service_file_in_use("/ROOTF/GAMES/Elite.ssd"), "...and the interlock has the file it opened");
      f_close_cmd(4);
      ok(f_open_cmd(4, "..\\BEEB.MMB", FA_READ) != FR_OK, "\"..\\\" (FatFs splits on it) is refused");
      ok(f_open_cmd(4, "GAMES\\..\\..\\BEEB.MMB", FA_READ) != FR_OK, "...deeper too");
      ok(f_open_cmd(4, "/. ./BEEB.MMB", FA_READ) != FR_OK, "...and dots with spaces (FatFs refuses that one too)");
      ok(opens(4, "Pi1MHz/ROMF.rom", 7) && opens(4, "/Pi1MHz/ROMF.rom", 7),
         "the Pi's own folder stays at the card's root");
      ok(fat_service_file_in_use("/Pi1MHz/ROMF.rom") == false, "(closed again)");
      ok(f_open_cmd(4, "Pi1MHz/ROMF.rom", FA_READ) == FR_OK && fat_service_file_in_use("/Pi1MHz/ROMF.rom"),
         "...and is recorded at the root");
      f_close_cmd(4);
      memset(blk(4), 0, 256); blk(4)[0] = 10; strcpy((char *)blk(4) + 1, "NEWDIR");
      ok(go(4) == FR_OK && f_stat("/ROOTF/NEWDIR", &fi) == FR_OK && f_stat("/NEWDIR", &fi) != FR_OK,
         "*CDIR makes it in the folder");
      ok(slot_chdir(11, "/GAMES") == FR_OK && dir_block(11, 0) == FR_OK && ent_is(2, "ELITE   SSD"),
         "a slot's own directory is in the folder");
      memset(blk(4), 0, 16);
      blk(4)[0] = 0; blk(4)[1] = 0;
      put32(blk(4) + 4, BUF); put32(blk(4) + 8, 0); put32(blk(4) + 12, 1);
      ok(go(4) == RES_PARERR, "no raw sectors: MMFS's own FAT code would find the root's BEEB.MMB");
      /* a kept file is not reopened in another folder after a reset */
      ok(f_open_cmd(5, "/BEEB.MMB", 0x80 | FA_READ) == FR_OK, "a kept open of BEEB.MMB");
      ok(rw_cmd(5, 4, 0, 512) == FR_OK && data_ok(0, 512, 5), "...read");
      bbc_reset();
      ok(rw_cmd(5, 4, 0, 512) == FR_OK && data_ok(0, 512, 5), "same folder: reopened after a reset");
      assert(f_mkdir("/ROOTG") == FR_OK);
      make_file("/ROOTG/BEEB.MMB", 8192, 8);   /* the same name in the other folder */
      folder = "/ROOTG"; folder_gen++;
      bbc_reset();
      ok(rw_cmd(5, 4, 0, 512) != FR_OK, "a new folder at the reset: the kept file is not reopened in it");
      f_close_cmd(5);

      puts("-- beeb_folder that is not there");
      folder = "/NOTHERE"; folder_gen++;
      bbc_reset();
      ok(f_open_cmd(4, "/BEEB.MMB", FA_READ) != FR_OK, "the Beeb's files fail: never the card root's");
      ok(f_open_cmd(4, "/X.TXT", FA_WRITE | FA_CREATE_ALWAYS) != FR_OK && f_stat("/X.TXT", &fi) != FR_OK,
         "...nothing is made at the root");
      memset(blk(4), 0, 256); blk(4)[0] = 10; strcpy((char *)blk(4) + 1, "D");
      ok(go(4) != FR_OK && f_stat("/NOTHERE", &fi) != FR_OK, "...and the folder is not made");
      ok(opens(4, "Pi1MHz/ROMF.rom", 7), "the Pi's own folder still works");

      folder = ""; folder_gen++;
      bbc_reset();
      ok(opens(4, "/BEEB.MMB", 4), "no folder: the card's root again");
#undef CWD
   }

   printf("%d checks, %d failures\n", checks, fails);
   if (fails == 0) puts("FATFILES TESTS PASSED");
   return fails ? 1 : 0;
}
