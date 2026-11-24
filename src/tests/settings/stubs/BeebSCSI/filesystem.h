#pragma once
#include <stdbool.h>
#include <stdint.h>
uint32_t filesystemReadFile(const char *filename, uint8_t **address, unsigned int max_size);
bool filesystemWriteFileSafe(const char *filename, const uint8_t *address, uint32_t length);
bool filesystemStorageOnUsb(void);
bool filesystemStorageOnSmb(void);
uint8_t filesystemGetLunDirectory(void);
uint8_t filesystemGetLunDirectoryVFS(void);
