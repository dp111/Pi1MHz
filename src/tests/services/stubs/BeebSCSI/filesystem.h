#pragma once
/* Host-test stub of BeebSCSI filesystem.h. */
#include <stdbool.h>

#include <stddef.h>
#include <stdint.h>

bool filesystemMount(void);
bool filesystemDismount(void);
void filesystemRegisterEject(bool (*eject)(void), void (*inserted)(void));
void filesystemRegisterRemount(void (*closing)(void));
bool filesystemHostPathBusy(const char *path);
uint32_t filesystemReadFile(const char *filename, uint8_t **address, unsigned int max_size);
const char *filesystemStorageRoot(void);
bool filesystemStoragePath(const char *path, char *buf, size_t size);
bool filesystemStorageOnUsb(void);
bool filesystemStorageOnSmb(void);
bool filesystemStorageOffCard(void);
bool filesystemPathOnCard(const char *path);
bool filesystemPiFolder(const char *path);
bool filesystemNamesVolume(const char *path);
#define FILESYSTEM_FOLDER_MAX 64u
#define FILESYSTEM_REFUSED_PATH "/?"
const char *filesystemStorageFolder(void);
uint8_t filesystemStorageFolderGen(void);
bool filesystemHostToBeeb(const char *host, char *buf, size_t size);
