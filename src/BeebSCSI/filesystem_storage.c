/* Where a path the Beeb names lives: on the SD card, the USB flash drive
   (storage=usb, FatFs volume "1:") or the network share (storage=smb, "2:",
   fsroute.c).  The choice itself - filesystemStorageRoot, decided at each
   BBC reset - is in filesystem.c; this is only the rule for a path, apart so
   the host tests of its users (the FAT service) link the real one. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "filesystem.h"

/* /Pi1MHz is the Pi's own folder - Pi1MHz.cfg, the helpers' ROMs (which the
   6502 helper code opens through the FAT service as "Pi1MHz/<name>.rom"),
   6502code.bin - and stays on the card whatever storage= says. */
bool filesystemPiFolder(const char *path)
{
   while (*path == '/')
      path++;
   return strncasecmp(path, "Pi1MHz/", 7) == 0;
}

/* "N:..." - a FatFs volume prefix. */
bool filesystemNamesVolume(const char *path)
{
   return path[0] >= '0' && path[0] <= '9' && path[1] == ':';
}

/* A part of the path that FatFs or the share would take as "..": dots
   (two or more) and spaces only - FatFs drops trailing dots and spaces -
   between '/' or '\\' separators, which FatFs both splits on. */
static bool filesystemPathClimbs(const char *path)
{
   for (const char *p = path; *p != '\0'; ) {
      unsigned int dots = 0, other = 0;
      for (; *p != '\0' && *p != '/' && *p != '\\'; p++) {
         if (*p == '.')
            dots++;
         else if (*p != ' ')
            other++;
      }
      if (dots >= 2u && other == 0u)
         return true;
      if (*p != '\0')
         p++;
   }
   return false;
}

bool filesystemStoragePath(const char *path, char *buf, size_t size)
{
   /* A path naming its own volume ("0:...") is left as it is, and so is
      one in the Pi's own folder - without asking for the root, so neither
      ever waits for the power-on decision. */
   bool own = filesystemNamesVolume(path) || filesystemPiFolder(path);
   const char *root = own ? "" : filesystemStorageRoot();
   const char *folder = own ? "" : filesystemStorageFolder();
   const char *sep = "";
   if (folder[0] != '\0') {
      if (filesystemPathClimbs(path))
         return false;                  /* never out of the folder */
      /* under the folder, a relative name is from it, and "/" is it */
      const char *p = path;
      while (*p == '/')
         p++;
      if (*p == '\0')
         path = p;
      else if (path[0] != '/')
         sep = "/";
   }
   int n = snprintf(buf, size, "%s%s%s%s", root, folder, sep, path);
   return n >= 0 && (size_t)n < size;
}

bool filesystemHostToBeeb(const char *host, char *buf, size_t size)
{
   const char *folder = filesystemStorageFolder();
   /* the Pi's own folder stays at the card's root, and the Beeb names it
      there too (filesystemStoragePath) */
   if (folder[0] == '\0' || filesystemPiFolder(host)) {
      int n = snprintf(buf, size, "%s", host);
      return n >= 0 && (size_t)n < size;
   }
   const char *f = folder + 1;            /* "Games/Sub" */
   size_t fl = strlen(f);
   while (*host == '/')
      host++;
   size_t hl = strlen(host);
   while (hl > 0u && host[hl - 1u] == '/')
      hl--;
   const char *beeb;
   if (hl <= fl && strncasecmp(host, f, hl) == 0 && (hl == 0u || f[hl] == '\0' || f[hl] == '/'))
      beeb = "/";                          /* the folder or one above it */
   else if (hl > fl && strncasecmp(host, f, fl) == 0 && host[fl] == '/')
      beeb = host + fl;                    /* "/rest" */
   else
      return false;
   size_t bl = (beeb[0] == '/' && beeb[1] == '\0') ? 1u : hl - fl;
   if (bl + 1u > size)
      return false;
   memcpy(buf, beeb, bl);
   buf[bl] = '\0';
   return true;
}

/* Is this path, as the Beeb names it, on the card?  Yes unless the storage
   is decided on the drive or the share - and even then, the Pi's own folder
   is.  Never decides, so never waits: undecided is the card, the cautious
   side for the host-write interlocks. */
bool filesystemPathOnCard(const char *path)
{
   return !filesystemStorageOffCard() || filesystemPiFolder(path);
}
