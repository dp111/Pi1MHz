/************************************************************************
	filesystem.h

	BeebSCSI filing system functions
    BeebSCSI - BBC Micro SCSI Drive Emulator
    Copyright (C) 2018 Simon Inns

	This file is part of BeebSCSI.

    BeebSCSI is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

	Email: simon.inns@gmail.com

************************************************************************/

#ifndef FILESYSTEM_H_
#define FILESYSTEM_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

// Read/Write sector buffer (must be 256 bytes minimum)
// Testing shows that this is optimal when it matches the sector size of
// the SD card (which is 512 bytes).
#define SECTOR_BUFFER_SIZE	 (16*1024)

#define MAX_LUNS 16

// Calculate the length of the sector buffer in 256 byte sectors
#define SECTOR_BUFFER_LENGTH	(SECTOR_BUFFER_SIZE / 256)

// The block sizes the data path takes: an Adaptec board has 256, 512 or
// 1024, a drive with its own controller 128 to 2048
// (filesystemGetLunDataBlockSize)
#define MIN_BLOCK_SIZE 128
#define MAX_BLOCK_SIZE 2048

// The default '33' is from the ACB-4000 which uses MFM encoding. The later
// ACB-4070 which Acorn used in the FileStore product uses RLL encoding and
// allows for a higher density of sectors per track.
#define DEFAULT_SECTORS_PER_TRACK 33
#define DEFAULT_BLOCK_SIZE 256


// Minimum geometry details needed to operate the LUN
// This saves looking them up again in the future
struct HDGeometry
{
	uint32_t BlockSize;				// This will almost always be 256
	uint32_t Cylinders;
	uint8_t  Heads;
	uint16_t SectorsPerTrack;		// default is 33
	uint16_t Interleave;				// doesn't really matter for BeebSCSI
};

// External prototypes
void filesystemInitialise(uint8_t scsijuke);
void filesystemInitialiseVFS(uint8_t vfsjuke);
void filesystemReset(void);
void filesystemRegisterEject(bool (*eject)(void), void (*inserted)(void));
bool filesystemEject(void);
bool filesystemInsert(void);
bool filesystemEjected(void);
void filesystemRegisterRemount(void (*closing)(void));
bool filesystemMounted(void);

/* Where the Beeb's storage lives - see filesystem.c (the choice) and
   filesystem_storage.c (the rule for a path): "" (the SD card), "1:" (the
   USB drive, storage=usb) or "2:" (the network share, storage=smb).
   Decided at the first use after a BBC reset; main loop only.
   filesystemStoragePath puts it, and the beeb_folder below, in front of a
   path (one naming its own volume, or in the Pi's own /Pi1MHz folder, is
   left alone; with a folder, a relative one is taken from it); false if it does
   not fit. */
const char *filesystemStorageRoot(void);
bool filesystemStoragePath(const char *path, char *buf, size_t size);
/* The storage is decided on the drive / on the share.  Never wait. */
bool filesystemStorageOnUsb(void);
bool filesystemStorageOnSmb(void);
/* ... on either: the Beeb's files are not on the card, so the host-side
   interlocks (whose paths are on the card) have none of them to guard. */
bool filesystemStorageOffCard(void);
/* The Beeb chooses the storage itself (*FX147,203,4/5/6): the card, the USB
   drive or the share, overriding storage= until the Pi restarts.  Takes
   effect at the next filesystemReset (the caller's eject + insert).  False,
   choice unchanged, for the drive when none is mounted and for the share
   when none is set up (smb_server, smb_share). */
typedef enum { STORAGE_SD, STORAGE_USB, STORAGE_SMB } filesystem_storage_t;
bool filesystemChooseStorage(filesystem_storage_t storage);
/* A path as the Beeb names it is on the card: the storage is, or it is in
   the Pi's own /Pi1MHz folder.  Never waits. */
bool filesystemPathOnCard(const char *path);
/* The path ("Pi1MHz/...", leading '/'s or none) is in the Pi's own folder,
   which stays on the card whatever the storage. */
bool filesystemPiFolder(const char *path);
/* The path names its own FatFs volume ("0:...", "1:...", "2:..."). */
bool filesystemNamesVolume(const char *path);

/* beeb_folder (Pi1MHz.cfg): the folder on the storage that the Beeb sees as
   its root - "" (none, the volume's root) or "/Games", normalised.  Read at
   each BBC reset with the storage; filesystemStoragePath and the LUN, VFS
   and FAT-transfer names put it after the volume.  The Pi's own /Pi1MHz
   folder and a path naming its own volume stay where they are.  A folder
   that is not there is not made: the Beeb's files fail until it is. */
#define FILESYSTEM_FOLDER_MAX 64u               /* with its NUL */
/* A path that must fail stands in as this: a wildcard, which FatFs
   (FR_INVALID_NAME) and every SMB server refuse in a name.  Not 0x7F,
   which NTFS and Samba take as a name's character. */
#define FILESYSTEM_REFUSED_PATH "/?"
const char *filesystemStorageFolder(void);
/* Changes when a reset reads a different folder: a file kept open across
   a reset by its Beeb path (fat_service) is not reopened in another. */
uint8_t filesystemStorageFolderGen(void);
/* The /status row's words for it: NULL with no folder set. */
const char *filesystemStorageFolderState(void);
/* A card path as the Beeb names it under the folder: "/" for the folder,
   or any folder above it, which hold all the Beeb's files; false for a
   path outside it.  With no folder, or in /Pi1MHz, the path itself. */
bool filesystemHostToBeeb(const char *host, char *buf, size_t size);

bool filesystemMount(void);
bool filesystemDismount(void);
void filesystemStopDirectoryLuns(uint8_t firstLun);

bool filesystemCheckLunImage(uint8_t lunNumber);

void filesystemSetLunDirectory(uint8_t scsiHostID, uint8_t lunDirectoryNumber);
uint8_t filesystemGetLunDirectory(void);
uint8_t filesystemGetLunDirectoryVFS(void);

// Indexes into the scsiattributes key table (and each LUN's parsed
// keyvalues) - must match the table order in filesystem.c
enum parserkeyvalueenum {
    TITLE,
    DESCRIPTION,
    INQUIRY,
    MODEPARAMHEADER,
    LBADESCRIPTOR,
    MODEPAGE0,
    MODEPAGE1,
    WRITPAGE1,
    MODEPAGE3,
    WRITPAGE3,
    MODEPAGE4,
    MODEPAGE32,
    MODEPAGE33,
    MODEPAGE35,
    MODEPAGE36,
    MODEPAGE37,
    MODEPAGE38,
    MASKPAGE1,
    MASKPAGE3,
    MASKPAGE4,
    MASKPAGE32,
    MASKPAGE33,
    MASKPAGE35,
    MASKPAGE36,
    MASKPAGE37,
    MASKPAGE38,
    FDEFPAGE1,
    FDEFPAGE3,
    FDEFPAGE4,
    FDEFPAGE32,
    FDEFPAGE33,
    FDEFPAGE35,
    FDEFPAGE36,
    FDEFPAGE37,
    FDEFPAGE38,
    PAGECONTROL,
    TRACKFORMAT,
    LDUSERCODE,
    LDVIDEOXOFFSET,
    LDVIDEOYOFFSET
};

/* Read one value (TITLE or DESCRIPTION) of the mounted VFS disc from
   its already-parsed attributes into out (NUL-terminated, maxLen incl
   NUL). False if not mounted / key absent. For the disc menu. */
bool filesystemReadVFSCfgTextDir(uint8_t dir, enum parserkeyvalueenum key, char *out, uint32_t maxLen);
/* An INTEGER key from a side's scsi0.cfg (mounted side: the parsed cache;
   any other: a parse of that directory's file).  *out is left alone when the
   key is absent, so pass the default in. */
bool filesystemReadVFSCfgIntDir(uint8_t dir, enum parserkeyvalueenum key, int *out);
uint8_t filesystemVFSDirType(uint8_t dir);   /* 2 = scsi0.dat, 1 = video.pvf, 0 = none */

/* True when the current /BeebVFS<n> holds a video.pvf - the volume-present
   marker. Cheap (cached); used by the F-code path so a video-only disc
   (no scsi0.dat) can still be driven by the player F-codes. */
bool filesystemVFSVolumePresent(void);
bool filesystemVFSDatPresent(void);
bool filesystemVFSDirPresent(uint8_t dir);

/* Upstream BeebSCSI functions with no caller here: named gates, not
   deletion, so future BeebSCSI diffs stay clean. */
#define BEEBSCSI_TEST_LUN_STATUS 0   /* filesystemTestLunStatus: no caller */
#define BEEBSCSI_UCD_USER_CODE   0   /* filesystemGetUserCodeFromUcd: never ported - the user code is LDUserCode in the .cfg */
#define BEEBSCSI_GET_CYL_HEADS   0   /* filesystemGetCylHeads: no caller */

bool filesystemSetLunStatus(uint8_t lunNumber, bool lunStatus);
bool filesystemReadLunStatus(uint8_t lunNumber);
#if BEEBSCSI_TEST_LUN_STATUS
bool filesystemTestLunStatus(uint8_t lunNumber);
#endif
void filesystemReadLunUserCode(uint8_t lunNumber, uint8_t userCode[5]);

#if BEEBSCSI_UCD_USER_CODE
void filesystemGetUserCodeFromUcd(uint8_t lunDirectoryNumber, uint8_t lunNumber);
#endif
/* A side's LaserDisc video: its presence marks a VFS volume */
#define VFS_VIDEO_FILENAME "video.pvf"
/* /BeebVFS<dir>/<name> on the Beeb's storage, for any side */
void filesystemVFSFilePath(uint8_t dir, const char *name, char *buf, size_t size);
bool filesystemCheckExtAttributes( uint8_t lunNumber);
void filesystemConfigToLunGeometry(uint8_t lunNumber);
void filesytemdattoconfigGeometry(uint8_t lunNumber);
void filesystemLunToconfigGeometry(uint8_t lunNumber);

void filesystemSetLunBlockSize(uint8_t lunNumber, uint32_t blockSize);
void filesystemCopyPage0toPage4(uint8_t lunNumber);
void filesystemCopyPage4toPage0(uint8_t lunNumber);

#if BEEBSCSI_GET_CYL_HEADS
void filesystemGetCylHeads( uint8_t lunNumber, uint8_t *returnbuf);
#endif
uint32_t filesystemGetLunBlockSize(uint8_t lunNumber);
uint32_t filesystemGetLunDataBlockSize(uint8_t lunNumber);
uint32_t filesystemGetheadspercylinder(uint8_t lunNumber);
uint32_t filesystemGetLunCylinders(uint8_t lunNumber);
uint32_t filesystemGetDriveGeneration(void);
uint32_t filesystemGetLunSPTSize( uint8_t lunNumber);
uint32_t filesystemGetLunTotalSectors(uint8_t lunNumber);
uint32_t filesystemGetLunTotalBytes(uint8_t lunNumber);

bool filesystemCreateLunImage(uint8_t lunNumber);
bool filesystemCreateLunDescriptor(uint8_t lunNumber);
bool filesystemReadLunDescriptor(uint8_t lunNumber);
bool filesystemWriteAttributes(uint8_t lunNumber);
bool filesystemStartLunForFormat(uint8_t lunNumber);
bool filesystemSaveFormatGeometry(uint8_t lunNumber, uint16_t sectorsPerTrack, uint32_t blockSize,
                                  uint16_t interleave, bool page4);
void filesystemRemoveEmptyLunImage(uint8_t lunNumber);
bool filesystemGetLunTrackFormat(uint8_t lunNumber, uint32_t *track, uint32_t *overhead, uint32_t *spare);
bool filesystemFormatLun(uint8_t lunNumber, uint8_t dataPattern);

// Host-side (MTP / WebDAV) write interlock -- see filesystem.c
bool   filesystemHostPathBusy(const char *path);
int8_t filesystemLunFromHostPath(const char *path);
void   filesystemHostLockLun(int8_t lunNumber, bool lock);
bool   filesystemLunHostLocked(uint8_t lunNumber);
void   filesystemHostRevokeLun(uint8_t lunNumber);
bool   filesystemHostLunRevoked(uint8_t lunNumber);

bool filesystemOpenLunForRead(uint8_t lunNumber, uint32_t startSector, uint32_t requiredNumberOfSectors);
bool filesystemReadNextSector(uint8_t lunNumber, uint8_t **buffer);
bool filesystemCloseLunForRead(uint8_t lunNumber);
bool filesystemOpenLunForWrite(uint8_t lunNumber, uint32_t startSector, uint32_t requiredNumberOfSectors);
bool filesystemWriteNextSector(uint8_t lunNumber, uint8_t const buffer[]);
bool filesystemCloseLunForWrite(uint8_t lunNumber);

char * filesystemGetInquiryData(uint8_t lunNumber, size_t * length);
char * filesystemGetModeParamHeaderData(uint8_t lunNumber, size_t * length);
char * filesystemGetLBADescriptorData(uint8_t lunNumber, size_t * length);
char * filesystemGetModePageData(uint8_t lunNumber, uint8_t page, size_t * length);
char * filesystemGetMaskPageData(uint8_t lunNumber, uint8_t page, size_t * length);
char * filesystemGetFDefPageData(uint8_t lunNumber, uint8_t page, size_t * length);
bool filesystemPageControlCCS(uint8_t lunNumber);
int filesystemWriteModePageData(uint8_t lunNumber, uint8_t page, uint8_t len, const uint8_t * Buffer);
int filesystemMergeModePageData(uint8_t lunNumber, uint8_t page, uint8_t declared, uint8_t received,
                                const uint8_t * Buffer, bool driveRules);
size_t filesystemModePageAfterSelect(uint8_t lunNumber, uint8_t page, const char * base, size_t baseLength,
                                     uint8_t declared, uint8_t received, const uint8_t * Buffer, uint8_t out[256]);
void filesystemSetModePageRaw(uint8_t lunNumber, uint8_t page, const uint8_t * data, size_t length);
/* The numeric fields of pages 3 and 4 (offsets into the page, counting the
   code and length bytes); NULL and 0 for any other page. */
typedef struct { uint8_t start; uint8_t size; } modePageField_t;
const modePageField_t * filesystemModePageFields(uint8_t page, size_t * count);

/* The controller's rules this layer follows, owned by scsi.c, which lends
   them with filesystemSetDrivePolicy (NULL: the defaults, Mixed and Auto).
   page0IsDriveList: ModePage0 is the Adaptec's drive parameter list and
   carries the geometry (ACB, SASI, Mixed); false on a drive with its own
   controller, where page 0 is an ordinary page and the geometry is page 4
   alone.  geometryFromCfgOnly: DriveGeometry=CFG, a .cfg without its
   geometry page gets none made up; false (Auto) deduces it. */
typedef struct {
   bool page0IsDriveList;
   bool geometryFromCfgOnly;
} filesystemDrivePolicy_t;
void filesystemSetDrivePolicy(const filesystemDrivePolicy_t *policy);

/* A big-endian number of `size` bytes at `start` in a mode page or the
   block descriptor (a .cfg's page is char *, a bus buffer uint8_t *). */
static inline uint32_t modePageGetField(const void *page, unsigned int start, unsigned int size)
{
   const uint8_t *p = (const uint8_t *)page;
   uint32_t value = 0;
   for (unsigned int i = 0; i < size; i++)
      value = (value << 8) | p[start + i];
   return value;
}

static inline void modePagePutField(void *page, unsigned int start, unsigned int size, uint32_t value)
{
   uint8_t *p = (uint8_t *)page;
   for (unsigned int i = size; i-- > 0; value >>= 8)
      p[start + i] = (uint8_t)value;
}

/* Page 3 (format parameters): its 16-bit fields used here */
#define MODEPAGE3_SECTORS_PER_TRACK 10   /* bytes 10-11 */
#define MODEPAGE3_BLOCK_SIZE        12   /* bytes 12-13: data bytes per sector */
#define MODEPAGE3_INTERLEAVE        14   /* bytes 14-15 */

static inline uint16_t modePage3Get(const void *page3, unsigned int field)
{
   return (uint16_t)modePageGetField(page3, field, 2);
}

static inline void modePage3Put(void *page3, unsigned int field, uint16_t value)
{
   modePagePutField(page3, field, 2, value);
}

/* The block descriptor's block length: bytes 5-7 */
#define LBADESCRIPTOR_BLOCK_SIZE 5

bool filesystemSetFatDirectory(const uint8_t * buffer);
bool filesystemGetFatFileInfo(uint32_t fileNumber, uint8_t *buffer);
bool filesystemOpenFatForRead(uint32_t fileNumber, uint32_t blockNumber);
bool filesystemReadNextFatBlock(uint8_t *buffer);
bool filesystemCloseFatForRead(void);

uint32_t filesystemReadFile(const char * filename, uint8_t **address, unsigned int max_size);

/* Attach a FatFs fast-seek cluster link map to an open file, sized to the
   file's real fragmentation (FatFs's CREATE_LINKMAP size-negotiation is
   wrapped here so callers never touch cltbl[] themselves). The map lives
   in *map/ *entries, which the caller owns across reopens; returns false
   if the file must fall back to slow seeks. (Only declared for callers
   that already include ff.h - most filesystem.h users do not.) */
#ifdef FF_DEFINED
bool filesystemAttachLinkMap(FIL *file, DWORD **map, uint32_t *entries);
/* The mounted FatFs object (read-only geometry access for the webserver's
   incremental free-space scan), or NULL when no card is mounted. */
FATFS *filesystemGetFsObject(void);
#endif
uint32_t filesystemWriteFile(const char * filename, const uint8_t *address, uint32_t max_size);
/* Verified write-and-swap for files whose existing copy matters (.cfg and
   the like): writes <name>.new, reads it back to check it, then renames.
   See the comment on the definition. */
bool filesystemWriteFileSafe(const char * filename, const uint8_t *address, uint32_t length);
#endif /* FILESYSTEM_H_ */