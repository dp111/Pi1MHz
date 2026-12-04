/* Minimal HTTP file-browser webserver for Pi1MHz.
 *
 * Built directly on the lwIP raw/callback TCP API (NO_SYS=1).  Serves a
 * home page, a status page and a file browser that can list folders on
 * the SD card, download files and upload files (multipart/form-data).
 *
 * HTTP/1.1 persistent connections are supported: each kept-alive socket
 * carries up to WS_KEEP_ALIVE_MAX_REQUESTS requests before being torn
 * down; an idle keep-alive connection is closed after ~30 s by the
 * existing ws_poll deadline.  Clients that send "Connection: close"
 * (or HTTP/1.0) still get one-request-per-connection behaviour as
 * before.
 */

#include "webserver.h"

#include "md5.h"
#include "wifi.h"
#include "wifi_lwip.h"
#include "lwip_util.h"
#include "sdio.h"
#include "framebuffer_export.h"
#include "../BeebSCSI/fatfs/ff.h"
#include "../BeebSCSI/filesystem.h"   /* filesystemHostPathBusy() - LUN interlock */
#include "../BeebSCSI/fatfs/diskio.h"  /* disk_read - incremental FAT free scan */
#include "../services.h"              /* fat_service_file_in_use() - MMFS/FAT interlock */
#include "../wifi_service.h"        /* NTP server on /status */
#include "../usb/mtp_fs.h"
#include "../usb_ether.h"           /* Ethernet rows on /status */
#include "../rpi/screen.h"
#include "../rpi/display_mode.h"   /* Display mode row on /status */
#include "../rpi/h264dec.h"           /* frame count on /status */
#include "../rpi/audio.h"             /* owner/rate/underruns on /status */
#include "../rpi/hdmi_audio.h"
#include "../rpi/block.h"
#include "../rpi/rpi.h"               /* boot stage + crash record on /status */
#include "../rpi/cache.h"              /* clean the boot-stage block before a deliberate reboot */
#include "../videoplayer.h"
#include "../BeebSCSI/fcode.h"
#include "../framebuffer/framebuffer.h"   /* fb_vdu_log_text for /vdulog */
#include "../harddisc_emulator.h"
#include "../BeebSCSI/scsi.h"
#include "../rpi/exceptions.h"
#include "../rpi/info.h"
#include "../rpi/systimer.h"
#include "../rpi/hwrng.h"             /* the digest-auth secret */
#include "../Pi1MHz.h"
#include "../rpi/asm-helpers.h"
#include "../AUN/aun_emulator.h"
#include "../serial_redirect.h"
#include "../serial_modem.h"
#include "../telnetd.h"
#include "../chainboot.h"
#include "../usb.h"
#include "../usb_mouse.h"
#include "../usb_storage.h"
#include "../ramprobe_api.h"          /* /bbc: the RAM probe */
#include "../ramprobe.h"              /* /probe: its page, which says how to turn it on when it's off */
#include "probe_page.h"
#include "../smb/smb_client.h"
#include "../lib/textparse.h"
#include "../config.h"                /* Config row on /status */
#include "../helpers.h"               /* Firmware row on /status */

#include "lwip/err.h"
#include "lwip/tcp.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ------------------------------------------------------------------ */
/* Tunables                                                            */
/* ------------------------------------------------------------------ */

#define WS_HEADER_MAX        2048u   /* max HTTP request-header bytes   */
#define WS_FILE_CHUNK        32768u  /* staging buffer / SD write burst   */
/* Reads are deliberately smaller than writes.  A big write burst is a win
   because the card charges per burst, but a big read is a main-loop stall:
   conn_pump refills on every ACK, and the RX service loop can drain several
   ACKs in one pass, so a 32 KB read multiplies into hundreds of KB of
   synchronous SD access in a single iteration - measured as multi-second ping
   spikes and 10% ICMP loss during a download.  8 KB keeps each refill short
   while still reaching FatFs's multiblock path. */
#define WS_READ_CHUNK        8192u
/* Downloads read a whole staging buffer at a time: dl_buf is already
   WS_FILE_CHUNK, and a sector-aligned 32 KB read is one FatFs multiblock
   CMD18 instead of four, the same reasoning the upload path uses for its
   write bursts.  Deliberately NOT the shared WS_READ_CHUNK - ws_copy_step
   runs one synchronous chunk per poll tick and wants the smaller one. */
#define WS_DL_READ_CHUNK     WS_FILE_CHUNK
#define WS_BOUNDARY_MAX      128u    /* multipart boundary text limit   */
#define WS_UPLOAD_HEAD_MAX   1024u   /* multipart part-header limit     */
#define WS_UPLOAD_WORK       2048u   /* upload scan working buffer      */
#define WS_PATH_MAX          512u    /* SD path / URL path limit        */
#define WS_LISTING_HARD_CAP  8000u   /* max directory entries listed    */
#define WS_POLL_INTERVAL     1u      /* tcp_poll ticks (1 = ~500ms, the floor) */
#define WS_POLL_LIMIT        60u     /* idle polls (~0.5s each) -> ~30s abort */
#define WS_ERROR_TEXT_MAX    128u
#define WS_FB_BMP_MAX        (6u * 1024u * 1024u)  /* exported BMP size cap */
#define WS_REBOOT_DELAY_US   (1500u * 1000u)       /* defer reboot ~1.5s */
#define WS_FREE_REFRESH_US   (5u * 1000u * 1000u)  /* SD-free-space cache TTL */
/* Digest auth: nonces are accepted for this long after they are issued.
   Five minutes is enough for any UI workflow without leaving an
   indefinite replay window. */
#define WS_NONCE_MAX_AGE_US  (5u * 60u * 1000000u)
/* Maximum body length we are willing to discard while answering an
   un-authenticated PUT that arrived with Expect: 100-continue.  Real
   uploads of well-behaved clients are smaller than the SD card; an
   attacker on the LAN flooding huge unauthenticated PUTs hits this
   cap and gets the connection torn down. */
#define WS_DRAIN_MAX_BYTES   (64u * 1024u * 1024u)
/* Maximum number of requests we will service on a single keep-alive
   TCP connection before forcing it closed.  Bounded so a misbehaving
   peer cannot pin a slot indefinitely; Windows Explorer's typical
   "list folder + write one file" dance is under 20 requests, so 100
   leaves headroom without making the cap meaningful in normal use. */
#define WS_KEEP_ALIVE_MAX_REQUESTS  100u
/* PROPFIND child-cache size and TTL.  Windows Explorer's
   MiniRedirector follows the parent Depth:1 PROPFIND with a separate
   Depth:0 PROPFIND for EVERY child it just saw - dozens of
   round-trips that each used to need their own f_stat against the
   cold FATFS window cache (~5-15 ms apiece on SD).  After a parent
   walk we cache the FILINFO of each child by its full SD path; the
   per-child PROPFINDs answer from this cache without touching SD.
   Sized for a typical directory; oversize directories simply miss
   the cache and fall back to f_stat as before.  TTL is short so a
   stale cache cannot mislead a client that legitimately races a
   PROPFIND with an external (non-DAV) writer. */
#define WS_PROPFIND_CACHE_MAX_CHILDREN  128u
#define WS_PROPFIND_CACHE_TTL_US        (5u * 1000000u)
/* Headers a WebDAV response may need to carry.  Sized for the worst case
   (WWW-Authenticate digest line + DAV / Allow). */
#define WS_AUTH_HEADER_MAX   256u

/* ------------------------------------------------------------------ */
/* Connection model                                                    */
/* ------------------------------------------------------------------ */

typedef enum {
   CONN_RECV_HEADER = 0,   /* accumulating the HTTP request headers     */
   CONN_RECV_UPLOAD,       /* streaming a multipart body to the SD card */
   CONN_RECV_DAV_PUT,      /* streaming a WebDAV PUT body to the SD card*/
   CONN_DAV_COPY,          /* copying SD->SD one chunk per tick         */
   CONN_SEND_MEM,          /* sending an in-memory response             */
   CONN_SEND_FILE,         /* sending a header then streaming a file    */
   CONN_SEND_FB,           /* sending a header then streaming the framebuffer */
   CONN_RECV_BBC,          /* gathering a /bbc/poke body into dl_buf, or a /bbc/shared one */
   CONN_BBC_WAIT           /* a /bbc POST with wait=1: answered when the probe is done */
} conn_state_t;

typedef enum {
   UP_PART_HEADER = 0,     /* reading the multipart part header         */
   UP_DATA,                /* streaming file bytes to the SD card       */
   UP_EPILOGUE,            /* upload finished, discarding trailing bytes*/
   UP_FAILED               /* upload failed, response already queued    */
} upload_state_t;

/* Transfer-Encoding: chunked (RFC 9112 §7.1) framing for a WebDAV PUT
   body - see dav_put_consume_chunked. */
typedef enum {
   DAV_CHUNK_SIZE = 0,     /* reading "<hex>[;ext]" CRLF (chunk-size line) */
   DAV_CHUNK_DATA,         /* streaming this chunk's data bytes            */
   DAV_CHUNK_DATA_CRLF,    /* skipping the CRLF that follows chunk data    */
   DAV_CHUNK_TRAILER       /* reading trailer field-lines / the final CRLF */
} dav_chunk_state_t;

typedef struct {
   struct tcp_pcb *pcb;
   conn_state_t    state;
   uint8_t         poll_count;
   /* HEAD response: queue exactly the same headers as GET would but
      drop the body bytes (file / framebuffer / multistatus etc.) in
      conn_pump.  RFC 9110 §9.3.2 - "the server MUST NOT send a
      content".  Browsers and Windows Explorer's WebDAV redirector
      both issue HEAD before some downloads and expect zero body. */
   bool            is_head;

   /* HTTP/1.1 keep-alive.  Set by process_request from the request's
      HTTP version + Connection header.  When true, conn_pump resets
      the connection back to CONN_RECV_HEADER after the response has
      been fully ACKed instead of calling conn_close.  This lets a
      single TCP socket carry multiple requests, which lets Windows
      Explorer's MiniRedirector keep its already-established Digest
      credentials and skip the 401-challenge / drain-then-retry dance
      on body-bearing PUTs - the slow "long pause" the user reported.
      Capped at WS_KEEP_ALIVE_MAX_REQUESTS per connection so a
      misbehaving client can't pin a slot forever. */
   bool            keep_alive;
   uint16_t        request_count;

   /* request header buffer */
   char    reqhdr[WS_HEADER_MAX + 1u];
   size_t  reqhdr_len;

   /* in-memory output (HTML body, or the HTTP header of a download) */
   char   *out;
   size_t  out_len;
   size_t  out_sent;

   /* file download */
   bool     dl_open;
   FIL      dl_file;
   uint32_t dl_remaining;
   bool     dl_eof;
   bool     dl_bench;      /* /bench.bin: body from RAM, no SD involved */
   uint8_t  dl_buf[WS_FILE_CHUNK];
   size_t   dl_buf_len;
   size_t   dl_buf_sent;

   /* framebuffer streaming (CONN_SEND_FB); reuses dl_buf to hold rows */
   framebuffer_export_info_t fb_info;
   uint32_t fb_row;
   bool     fb_stale;      /* geometry changed mid-stream: blank remaining rows */

   /* output accounting (for the close decision) */
   uint32_t bytes_queued;
   uint32_t bytes_acked;
   bool     producing_done;
   /* request bytes arrived while a response was in flight and were
      discarded (we do not implement pipelining): close instead of
      keep-alive so the client retries at once rather than stalling */
   bool     pipelined_bytes_dropped;
   /* Bytes of the current request's body still to be discarded before the
      next request may be parsed.  Set for a body-bearing verb whose handler
      does not consume the body (PROPFIND/PROPPATCH/LOCK/MKCOL) when the body
      trails the headers into later segments.  Draining these keeps the
      connection alive (avoiding a reconnect per request) without letting the
      stray body desync the next request.  Persists across
      conn_reset_for_next_request until it reaches zero. */
   uint32_t drain_remaining;
   /* A PUT or POST whose declared body has not all arrived with its
      headers.  Those verbs are not drained (their handlers read the body),
      so one answered before its handler took the body - an early error, a
      401 - must close instead; see ws_body_unread.  Set per request by
      process_request. */
   bool     req_body_pending;

   /* upload */
   upload_state_t up_state;
   bool     up_complete;
   bool     up_file_open;
   /* Multipart upload and WebDAV PUT are mutually exclusive (a
      connection is in either CONN_RECV_UPLOAD or CONN_RECV_DAV_PUT,
      never both), so share one FIL between them and gate access via
      the up_file_open / dav_put_open booleans.  Saves ~560 bytes
      per ws_conn_t with no behavioural change. */
   union {
      FIL up;     /* CONN_RECV_UPLOAD: the multipart-decoded file */
      FIL dav;    /* CONN_RECV_DAV_PUT: the WebDAV PUT body */
   } write_file;
   char     up_delim[WS_BOUNDARY_MAX + 8u];   /* "\r\n--" + boundary    */
   size_t   up_delim_len;
   char     up_head[WS_UPLOAD_HEAD_MAX + 1u];
   size_t   up_head_len;
   uint8_t  up_tail[WS_BOUNDARY_MAX + 8u];     /* held-back bytes        */
   size_t   up_tail_len;
   char     up_dir[WS_PATH_MAX];
   char     up_name[FF_LFN_BUF + 1];
   uint8_t  up_lun_p1;   /* LUN this upload writes, +1 (0 = not a LUN image) */
   /* True while a "<target>.part" temp exists on the card for this upload.
      The body streams into the temp and the real target is not touched until
      the transfer completes and a re-check passes (mirrors the WebDAV PUT
      path), so a disconnect or a Beeb open mid-upload cannot destroy a
      pre-existing file.  The temp path is rebuilt from up_dir+up_name rather
      than stored, so every site agrees on the name. */
   bool     up_temp_exists;
   uint32_t up_bytes_written;
   /* Staging for the multipart body, so the card sees whole WS_FILE_CHUNK
      bursts rather than one f_write per scanned segment - see
      upload_write_bytes.  Shares dl_buf, which the download and WebDAV paths
      cannot be using at the same time (the states are exclusive). */
   size_t   up_buf_len;

   /* WebDAV PUT streaming (CONN_RECV_DAV_PUT).  remaining starts at
      Content-Length and counts down as bytes are written to
      write_file.dav.  put_response_status / put_response_text are
      stashed so the 201/204 reply can be queued the moment the
      last body byte lands. */
   bool     dav_put_open;
   /* dav_put_draining: set when a PUT request arrived without valid
      digest credentials but Windows Explorer's MiniRedirector is
      waiting for the Expect: 100-continue handshake to complete.
      The standard "send 401 immediately" reply makes MiniRedirector
      cancel the request and refuse to retry, so the file just never
      uploads.  Instead we send 100 Continue, accept the body bytes
      into /dev/null (no temp file is opened), and once the full
      Content-Length is drained we send the 401 challenge - which
      MiniRedirector then retries cleanly with credentials.
      The dav_put_open flag stays false so dav_put_consume's f_write
      path is skipped; the dav_remaining counter still drives the
      drain.  Capped at WS_DRAIN_MAX_BYTES to avoid eating arbitrary
      uploads from an attacker on the LAN. */
   bool     dav_put_draining;
   uint32_t dav_remaining;
   /* Transfer-Encoding: chunked instead of a fixed Content-Length.
      Windows Explorer's MiniRedirector uses chunked PUTs in some
      client/registry configurations; rejecting them outright (as this
      server used to) is exactly the generic "cannot perform the
      requested operation" (Win32 0x8007003A) copy failure Explorer
      shows the user - reads/PROPFIND never carry a body so are never
      affected. dav_put_consume_chunked() decodes the chunk framing and
      feeds the data through dav_put_write_bytes(); dav_remaining is
      unused while chunked - the terminating chunk decides when the
      body ends, not a byte counter. */
   bool               dav_put_chunked;
   dav_chunk_state_t  dav_chunk_state;
   uint32_t           dav_chunk_remaining;  /* bytes left in this chunk, or CRLF-skip count */
   char               dav_chunk_linebuf[24];/* chunk-size / trailer line accumulator */
   bool               dav_chunk_line_overflow;/* line longer than linebuf: reject, don't truncate */
   size_t             dav_chunk_linelen;
   uint32_t           dav_chunk_drained;    /* cumulative bytes; only enforced while draining */
   int      dav_put_status;
   const char *dav_put_status_text;
   /* In-place ranged write (PUT with ?offset=N).  The body is written
      straight into the EXISTING file at the given byte offset - no
      temp, no truncate, no rename - so a client can patch a region of
      a large disc image (an MMB slot, a DFS catalogue) without
      re-uploading the whole file.  Bounded strictly to the file's
      current size; never creates or extends.  The Beeb-busy interlock
      is re-checked per flush (the bytes cannot be rolled back), the
      target's timestamp is preserved across the patch, and
      dav_put_finish skips the whole unlink/rename tail. */
   bool     dav_put_in_place;
   uint16_t dav_put_keep_fdate;   /* in-place: target's pre-patch mtime */
   uint16_t dav_put_keep_ftime;
   /* dav_put_target is the FINAL path the client asked us to PUT.
      dav_put_tmppath is where the body is actually written ("<target>.part")
      so a client disconnect halfway through an upload does not destroy a
      pre-existing file at dav_put_target.  On a clean upload we close the
      temp file, unlink the old target (if any) and f_rename the temp to
      the final name; on any error path we unlink the temp file. */
   char     dav_put_target[WS_PATH_MAX];
   char     dav_put_tmppath[WS_PATH_MAX + 8u];

   /* PROPPATCH date capture (CONN stays in send/header state; this rides
      the keep-alive drain).  Windows Explorer sends the Win32LastModified-
      Time XML body in a SEPARATE TCP segment from the PROPPATCH headers, so
      the in-segment parse misses it and the copied file keeps its default
      date.  When that happens we stash the target path, seed dl_buf (idle
      here) with the body bytes already present, and let conn_consume's drain
      loop append the trailing bytes; once the whole body is in we parse it
      and stamp the FAT mtime.  pp_capture gates the whole dance and, like
      drain_remaining, survives conn_reset_for_next_request. */
   bool     pp_capture;
   size_t   pp_buf_len;                  /* bytes of the body held in dl_buf */
   /* POST /bbc/poke with its bytes as the body (CONN_RECV_BBC): gathered in dl_buf, then
      handed to ramprobe_api_body with the query kept here.  POST /bbc/shared's body goes
      straight into shared memory instead, at bbc_dest. */
   uint32_t bbc_need, bbc_have;
   char     bbc_query[256];
   uint8_t *bbc_dest;                     /* dl_buf, or the place in shared memory */
   bool     bbc_shared;                   /* POST /bbc/shared: the bytes are the work */
   char     pp_path[WS_PATH_MAX];        /* target whose mtime we will stamp */

   /* PUT bodies arrive one ~1460-byte TCP segment at a time.  Writing
      each segment straight to f_write forced FatFs down its single-block
      (CMD24) path, one SD command per segment, which throttled large
      uploads to a crawl (the ~97% "pause" the user reported).  Instead we
      accumulate body bytes in the connection's dl_buf - idle during a PUT
      (it only holds outbound download/framebuffer data) - and flush it in
      whole-buffer, sector-aligned WS_FILE_CHUNK chunks so FatFs issues
      multiblock (CMD25) writes.  dav_put_buf_len is the fill level; the
      final partial buffer is flushed by dav_put_finish before f_close. */
   size_t   dav_put_buf_len;

   /* WebDAV COPY streaming (CONN_DAV_COPY).  Reads from copy_src,
      writes to copy_dst, one chunk per webserver_poll tick (reusing
      dl_buf to keep the per-connection footprint flat).  At source
      EOF the 201/204 status is queued via dav_put_send_response so
      the existing reply path covers it; copy_dst_existed picks
      which status code that uses. */
   bool     copy_src_open;
   bool     copy_dst_open;
   bool     copy_dst_existed;
   FIL      copy_src;
   FIL      copy_dst;
   /* kernel.now (a PUT, or the upload form): the image is gathered here in
      RAM - never written to the card - and handed to chainboot at the end. */
   uint8_t *kn_buf;
   uint32_t kn_len;
   uint32_t kn_cap;
} ws_conn_t;

typedef struct {
   char     name[FF_LFN_BUF + 1];
   uint32_t size;
   bool     is_dir;
} ws_dir_entry_t;

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

static struct tcp_pcb *g_ws_listener;
static bool            g_ws_ready;
static char            g_ws_error[WS_ERROR_TEXT_MAX + 1u];
static bool            g_ws_reboot_pending;
static uint32_t        g_ws_reboot_at;
/* Cached SD card byte counts.  f_getfree walks the FAT and can stall a
   slow / fragmented card for hundreds of ms - too long for a TCP
   callback to hold the cooperative poll loop.  webserver_poll
   refreshes these in the background; route_status reads
   g_ws_sd_free_mb, and WebDAV PROPFIND reads
   g_ws_sd_total_bytes / g_ws_sd_free_bytes to populate the
   quota-available-bytes / quota-used-bytes properties that Windows
   Explorer uses to display the share's free / total size.  Without
   the quota report Explorer falls back to a fabricated default
   (typically around 1 TB total) - the cause of the wildly wrong
   "Total size 929 GB" line in the WebDAV mount root. */
static bool            g_ws_sd_free_valid;
static bool            g_ws_sd_free_requested;  /* someone asked (/status or
   PROPFIND quota): refresh on demand only - no standing periodic sweep */

/* Mark the free-space figure as wanted and say whether the cache holds one.
   Callers that display it use this so a sweep is (re)started in the
   background only when somebody is actually looking. */
static bool ws_sd_free_request(void)
{
   g_ws_sd_free_requested = true;
   return g_ws_sd_free_valid;
}

static uint32_t        g_ws_sd_free_mb;
static uint64_t        g_ws_sd_total_bytes;
static uint64_t        g_ws_sd_free_bytes;
/* For MTP's GetStorageInfo: hand out the background-computed figures and
   queue a refresh.  f_getfree walks the whole FAT (~3 s on this card with
   FF_FS_NOFSINFO=3) - the exact stall this cache exists to avoid, and MTP
   used to pay it inline in tud_task on every storage query. */
bool webserver_sd_space(uint64_t* total, uint64_t* free_bytes)
{
   bool valid = ws_sd_free_request();
   *total = g_ws_sd_total_bytes;
   *free_bytes = g_ws_sd_free_bytes;
   return valid;
}

/* For callers that must answer NOW - the Beeb's FAT free-space service
   call and MTP GetStorageInfo - both of which used to run f_getfree
   inline and stall the whole poll loop for seconds on every query
   (FF_FS_NOFSINFO=3 means a full FAT walk).  They get the background
   sweep's figures instead; only if no sweep has ever completed is one
   blocking scan paid, and its result is cached, so the walk happens at
   most once rather than per query.  A refresh is queued either way, so
   the numbers converge on fresh ones.  False = no figure at all (no
   card): the caller reports an error rather than inventing zeroes. */
/* One synchronous f_getfree into the cached figures.  True on success (the
   cache is then valid); false leaves the cache exactly as it was. */
static bool ws_sd_read_free(void)
{
   FATFS *fs = NULL;
   DWORD nclst = 0u;
   if (f_getfree("", &nclst, &fs) != FR_OK || fs == NULL)
      return false;
   uint64_t cluster_bytes = (uint64_t)fs->csize * 512u;
   g_ws_sd_total_bytes = (uint64_t)(fs->n_fatent - 2u) * cluster_bytes;
   g_ws_sd_free_bytes  = (uint64_t)nclst * cluster_bytes;
   g_ws_sd_free_mb     = (uint32_t)(g_ws_sd_free_bytes / (1024u * 1024u));
   g_ws_sd_free_valid  = true;
   return true;
}

bool webserver_sd_space_now(uint64_t* total, uint64_t* free_bytes)
{
   if (!ws_sd_free_request())
      (void)ws_sd_read_free();
   *total = g_ws_sd_total_bytes;
   *free_bytes = g_ws_sd_free_bytes;
   return g_ws_sd_free_valid;
}
static uint32_t        g_ws_sd_free_age_us;

/* PROPFIND child cache (see WS_PROPFIND_CACHE_* above).  Populated
   when route_dav_propfind walks the children of a directory; queried
   by subsequent Depth:0 PROPFINDs on those children.  Invalidated by
   any DAV write method (route_dav_put / route_dav_delete /
   route_dav_mkcol / route_dav_move_or_copy).  The cache deliberately
   uses static storage to avoid heap fragmentation. */
typedef struct {
   char    path[WS_PATH_MAX];   /* full SD path of the child */
   FILINFO fno;
} ws_propfind_cache_entry_t;
static ws_propfind_cache_entry_t g_ws_propfind_cache_entries[WS_PROPFIND_CACHE_MAX_CHILDREN];
static size_t   g_ws_propfind_cache_count;
static uint32_t g_ws_propfind_cache_at_us;
static bool     g_ws_propfind_cache_valid;

static void ws_propfind_cache_invalidate(void)
{
   g_ws_propfind_cache_count = 0u;
   g_ws_propfind_cache_valid = false;
}

/* A DAV method just changed the SD filesystem (created, deleted, or renamed
   a file/dir).  Drop our own PROPFIND child cache AND poke MTP so its
   object-handle cache re-enumerates - otherwise a file deleted over WebDAV
   lingers in the Windows MTP view until the next OpenSession.  Call this only
   from actual mutation routes, never from the read/TTL paths (which would
   force a needless MTP rescan on every listing). */
static void ws_fs_mutated(void)
{
   ws_propfind_cache_invalidate();
   mtp_fs_notify_fs_changed();
}

static void ws_propfind_cache_begin(void)
{
   ws_propfind_cache_invalidate();
}

static void ws_propfind_cache_add(const char *path, const FILINFO *fno)
{
   if (g_ws_propfind_cache_count >= WS_PROPFIND_CACHE_MAX_CHILDREN)
      return;
   ws_propfind_cache_entry_t *e =
      &g_ws_propfind_cache_entries[g_ws_propfind_cache_count];
   strlcpy(e->path, path, sizeof e->path);
   e->fno = *fno;
   ++g_ws_propfind_cache_count;
}

static void ws_propfind_cache_commit(void)
{
   g_ws_propfind_cache_at_us = RPI_GetSystemTime();
   g_ws_propfind_cache_valid = true;
}

/* Returns true and fills *out if `path` is in the cache and the
   cache has not expired. */
static bool ws_propfind_cache_lookup(const char *path, FILINFO *out)
{
   if (!g_ws_propfind_cache_valid)
      return false;
   if ((RPI_GetSystemTime() - g_ws_propfind_cache_at_us)
       >= WS_PROPFIND_CACHE_TTL_US) {
      ws_propfind_cache_invalidate();
      return false;
   }
   for (size_t i = 0u; i < g_ws_propfind_cache_count; ++i) {
      if (strcmp(g_ws_propfind_cache_entries[i].path, path) == 0) {
         *out = g_ws_propfind_cache_entries[i].fno;
         return true;
      }
   }
   return false;
}

/* WebDAV COPY is per-tick: only one COPY may be in flight at a time
   so the bookkeeping is trivially a single pointer.  A second COPY
   arriving while one is active gets 503 Service Unavailable.  Cleared
   from conn_close / ws_err so a torn-down connection mid-copy doesn't
   leave a dangling reference. */
static ws_conn_t      *g_ws_active_copy;
/* The one /bbc request held for wait=1 (CONN_BBC_WAIT), answered from webserver_poll; let go
   when its connection goes, whichever way. */
static ws_conn_t      *g_ws_bbc_wait;
static void ws_bbc_wait_release(const ws_conn_t *c)
{
   if (g_ws_bbc_wait == c)
      g_ws_bbc_wait = NULL;
}

/* Live connections - lwIP holds them, this only lists them - so an SD card
   eject can tear down the ones with files open while the card is still
   there: conn_close closes them and drops a partial upload's ".part",
   instead of the dismount throwing their unsynced writes away. */
#define WS_LIVE_MAX MEMP_NUM_TCP_PCB
static ws_conn_t      *g_ws_live[WS_LIVE_MAX];

static void ws_live_add(ws_conn_t *c)
{
   for (unsigned int i = 0; i < WS_LIVE_MAX; i++)
      if (g_ws_live[i] == NULL) {
         g_ws_live[i] = c;
         return;
      }
}

static void ws_live_remove(const ws_conn_t *c)
{
   for (unsigned int i = 0; i < WS_LIVE_MAX; i++)
      if (g_ws_live[i] == c)
         g_ws_live[i] = NULL;
}

/* When the last byte moved on any connection.  Used to keep the free-space
   FAT walk out of the way of active transfers - see webserver_refresh_sd_free. */
static uint32_t        g_ws_last_io_us;
#define WS_FREE_QUIET_US 1000000u    /* server must be idle this long first */

static void ws_note_io(void)
{
   g_ws_last_io_us = Pi1MHz_now_us; /* same domain as the compare in
      webserver_refresh_sd_free - a fresh timer read here always exceeds the
      pass-cached Pi1MHz_now_us and the unsigned gate wraps, reading 'idle' */
}

/* LUN whose image the in-flight COPY is writing, or -1. Only one COPY runs at
   a time (route_dav_move_or_copy refuses a second), so one slot is enough.
   Every path that clears g_ws_active_copy goes through ws_copy_slot_release()
   so the lock cannot leak: a leaked one would leave that LUN unstartable
   until the next reboot. */
static int8_t          g_ws_copy_lun = -1;

static void ws_copy_slot_release(const ws_conn_t *c)
{
   if (g_ws_active_copy != c)
      return;
   g_ws_active_copy = NULL;
   filesystemHostLockLun(g_ws_copy_lun, false);
   g_ws_copy_lun = -1;
}

/* Rolling digest-auth nonce.  Regenerated lazily once it crosses
   WS_NONCE_MAX_AGE_US; clients are challenged with stale=true and
   re-authenticate transparently after that.  The server-side secret is
   128 bits from the hardware RNG (ws_seed_secret), so nonces cannot be
   predicted. */
#define WS_SECRET_WORDS        4u
#define WS_SECRET_TRIES        8u    /* hwrng attempts before settling for the fallback */
static char            g_ws_nonce[MD5_HEX_LEN + 1u];
static uint32_t        g_ws_nonce_issued_us;
static uint32_t        g_ws_nonce_counter;
static uint32_t        g_ws_nonce_secret[WS_SECRET_WORDS];
static bool            g_ws_nonce_secret_initialised;
static uint8_t         g_ws_nonce_secret_tries;

static void ws_set_error(const char *message)
{
   if (message == NULL) {
      g_ws_error[0] = '\0';
      return;
   }
   strlcpy(g_ws_error, message, sizeof g_ws_error);
}

/* ------------------------------------------------------------------ */
/* Dynamic string buffer                                               */
/* ------------------------------------------------------------------ */

typedef struct {
   char  *data;
   size_t len;
   size_t cap;
   bool   failed;
} ws_strbuf_t;

static void sb_init(ws_strbuf_t *sb)
{
   sb->data = NULL;
   sb->len = 0u;
   sb->cap = 0u;
   sb->failed = false;
}

static void sb_free(ws_strbuf_t *sb)
{
   free(sb->data);
   sb->data = NULL;
   sb->len = 0u;
   sb->cap = 0u;
}

static bool sb_reserve(ws_strbuf_t *sb, size_t extra)
{
   size_t need;
   size_t ncap;
   char  *nd;

   if (sb->failed)
      return false;

   need = sb->len + extra + 1u;
   if (need <= sb->cap)
      return true;

   ncap = (sb->cap == 0u) ? 1024u : sb->cap;
   while (ncap < need)
      ncap *= 2u;

   nd = realloc(sb->data, ncap);
   if (nd == NULL) {
      sb->failed = true;
      return false;
   }
   sb->data = nd;
   sb->cap = ncap;
   return true;
}

static void sb_putc(ws_strbuf_t *sb, char c)
{
   if (!sb_reserve(sb, 1u))
      return;
   sb->data[sb->len++] = c;
   sb->data[sb->len] = '\0';
}

static void sb_write(ws_strbuf_t *sb, const char *p, size_t n)
{
   if (n == 0u || !sb_reserve(sb, n))
      return;
   memcpy(sb->data + sb->len, p, n);
   sb->len += n;
   sb->data[sb->len] = '\0';
}

static void sb_puts(ws_strbuf_t *sb, const char *s)
{
   sb_write(sb, s, strlen(s));
}

static void sb_printf(ws_strbuf_t *sb, const char *fmt, ...)
   __attribute__((format(printf, 2, 3)));

static void sb_printf(ws_strbuf_t *sb, const char *fmt, ...)
{
   va_list ap;
   int     n;

   va_start(ap, fmt);
   n = vsnprintf(NULL, 0u, fmt, ap);
   va_end(ap);
   if (n < 0) {
      sb->failed = true;
      return;
   }
   if (!sb_reserve(sb, (size_t)n))
      return;
   va_start(ap, fmt);
   vsnprintf(sb->data + sb->len, (size_t)n + 1u, fmt, ap);
   va_end(ap);
   sb->len += (size_t)n;
}

/* ------------------------------------------------------------------ */
/* Small text helpers                                                  */
/* ------------------------------------------------------------------ */

static int ws_lc(int c)
{
   return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}


static bool ws_prefix(const char *prefix, const char *s)
{
   while (*prefix != '\0') {
      if (*prefix != *s)
         return false;
      ++prefix;
      ++s;
   }
   return true;
}

static bool ws_prefix_ci(const char *s, const char *prefix, size_t n)
{
   return strncasecmp(s, prefix, n) == 0;
}

static bool ws_prefix_ci_str(const char *s, const char *prefix)
{
   return ws_prefix_ci(s, prefix, strlen(prefix));
}

/* Case-insensitive substring search.  Returns a pointer into `hay` at
   the first match for `needle`, or NULL.  Used to scan HTTP header
   field values for tokens that may appear with arbitrary case (e.g.,
   "100-continue" in the Expect: field). */
static const char *ws_strcasestr(const char *hay, const char *needle)
{
   size_t nlen = strlen(needle);
   if (nlen == 0u)
      return hay;
   for (; *hay != '\0'; ++hay) {
      if (ws_prefix_ci(hay, needle, nlen))
         return hay;
   }
   return NULL;
}

static bool ws_is_unreserved(char c)
{
   return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
       || (c >= '0' && c <= '9')
       || c == '-' || c == '_' || c == '.' || c == '~';
}

/* Append `s` to `sb`, percent-encoding everything that is not safe in a
   URL path.  '/' is left intact so whole paths can be encoded at once. */
static void sb_urlpath(ws_strbuf_t *sb, const char *s)
{
   static const char hex[] = "0123456789ABCDEF";
   for (; *s != '\0'; ++s) {
      unsigned char c = (unsigned char)*s;
      if (ws_is_unreserved((char)c) || c == '/') {
         sb_putc(sb, (char)c);
      } else {
         sb_putc(sb, '%');
         sb_putc(sb, hex[c >> 4]);
         sb_putc(sb, hex[c & 0x0Fu]);
      }
   }
}

/* Append `s` to `sb`, escaping the HTML metacharacters. */
static void sb_html(ws_strbuf_t *sb, const char *s)
{
   for (; *s != '\0'; ++s) {
      switch (*s) {
         case '&':  sb_puts(sb, "&amp;");  break;
         case '<':  sb_puts(sb, "&lt;");   break;
         case '>':  sb_puts(sb, "&gt;");   break;
         case '"':  sb_puts(sb, "&quot;"); break;
         case '\'': sb_puts(sb, "&#39;");  break;
         default:   sb_putc(sb, *s);       break;
      }
   }
}

static int ws_memfind(const uint8_t *hay, size_t hlen,
                      const uint8_t *need, size_t nlen)
{
   size_t i;
   if (nlen == 0u || hlen < nlen)
      return -1;
   for (i = 0u; i + nlen <= hlen; ++i) {
      if (hay[i] == need[0] && memcmp(hay + i, need, nlen) == 0)
         return (int)i;
   }
   return -1;
}

/* Return the offset just past the blank line that ends a header block,
   or -1 if it has not been seen yet. */
static int ws_find_header_end(const char *buf, size_t len)
{
   size_t i;
   for (i = 0u; i + 1u < len; ++i) {
      if (buf[i] == '\n' && buf[i + 1u] == '\n')
         return (int)(i + 2u);
      if (i + 3u < len
          && buf[i] == '\r' && buf[i + 1u] == '\n'
          && buf[i + 2u] == '\r' && buf[i + 3u] == '\n')
         return (int)(i + 4u);
   }
   return -1;
}

static const char *ws_basename(const char *p)
{
   const char *b = p;
   const char *s;
   for (s = p; *s != '\0'; ++s) {
      if (*s == '/' || *s == '\\')
         b = s + 1;
   }
   return b;
}

static void ws_human_size(uint32_t bytes, char *buf, size_t n)
{
   if (bytes < 1024u) {
      snprintf(buf, n, "%lu B", (unsigned long)bytes);
   } else if (bytes < 1024u * 1024u) {
      snprintf(buf, n, "%lu.%lu KB",
               (unsigned long)(bytes / 1024u),
               (unsigned long)((bytes % 1024u) * 10u / 1024u));
   } else {
      snprintf(buf, n, "%lu.%lu MB",
               (unsigned long)(bytes / (1024u * 1024u)),
               (unsigned long)(((bytes / 1024u) % 1024u) * 10u / 1024u));
   }
}

static void ws_ip_str(const ip4_addr_t *a, char *buf, size_t n)
{
   char *s = ip4addr_ntoa(a);
   strlcpy(buf, (s != NULL) ? s : "0.0.0.0", n);
}

/* Store a 32-bit value little-endian (BMP headers are little-endian). */
static void ws_store_u32(uint8_t *p, uint32_t v)
{
   p[0] = (uint8_t)(v & 0xFFu);
   p[1] = (uint8_t)((v >> 8) & 0xFFu);
   p[2] = (uint8_t)((v >> 16) & 0xFFu);
   p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* Format a uint64_t as a decimal string into out[0..sz-1] (NUL
   terminated).  The bare-metal printf here has no %llu support, so
   format the digits by hand and hand the caller a printable %s.
   A uint64_t is at most 20 decimal digits, so a 21+ byte buffer is
   always enough; sz of 24 is the recommended call size. */
static void ws_format_u64(char *out, size_t sz, uint64_t v)
{
   char tmp[24];
   size_t n = 0u;

   if (sz == 0u)
      return;

   /* Extract digits in reverse, then copy them out in order.  The
      uint64_t division compiles to a libgcc __udivdi3 call which is
      already linked in via FatFs / md5, so this adds no new toolchain
      dependency. */
   do {
      tmp[n++] = (char)('0' + (unsigned int)(v % 10u));
      v /= 10u;
   } while (v != 0u && n < sizeof tmp);

   if (n >= sz)
      n = sz - 1u;
   {
      size_t i;
      for (i = 0u; i < n; ++i)
         out[i] = tmp[n - 1u - i];
      out[n] = '\0';
   }
}

/* ------------------------------------------------------------------ */
/* HTTP request parsing                                                */
/* ------------------------------------------------------------------ */

static bool ws_parse_request_line(const char *hdr, char *method, size_t msz,
                                  char *path, size_t psz)
{
   size_t i = 0u;
   size_t o = 0u;

   /* A method or target that does not fit is a malformed request, not a
      shorter one: truncating the target silently made a 560-character PUT
      land on a DIFFERENT file, and left the 414 guards downstream
      unreachable. */
   while (hdr[i] != '\0' && hdr[i] != ' '
          && hdr[i] != '\r' && hdr[i] != '\n') {
      if (o + 1u >= msz) {
         method[o] = '\0';          /* terminated on every path */
         return false;
      }
      method[o++] = hdr[i];
      ++i;
   }
   method[o] = '\0';
   if (hdr[i] != ' ')
      return false;

   while (hdr[i] == ' ')
      ++i;

   o = 0u;
   while (hdr[i] != '\0' && hdr[i] != ' '
          && hdr[i] != '\r' && hdr[i] != '\n') {
      if (o + 1u >= psz) {
         path[o] = '\0';
         return false;
      }
      path[o++] = hdr[i];
      ++i;
   }
   path[o] = '\0';
   return o > 0u;
}

/* Find the value of header `name` within hdr[0..limit). */
static bool ws_find_header(const char *hdr, size_t limit, const char *name,
                           char *out, size_t osz)
{
   size_t namelen = strlen(name);
   size_t i = 0u;

   /* skip the request line */
   while (i < limit && hdr[i] != '\n')
      ++i;
   if (i < limit)
      ++i;

   while (i < limit) {
      if (i + namelen < limit
          && ws_prefix_ci(hdr + i, name, namelen)
          && hdr[i + namelen] == ':') {
         size_t v = i + namelen + 1u;
         size_t o = 0u;
         while (v < limit && (hdr[v] == ' ' || hdr[v] == '\t'))
            ++v;
         while (v < limit && hdr[v] != '\r' && hdr[v] != '\n') {
            if (o + 1u < osz)
               out[o++] = hdr[v];
            ++v;
         }
         out[o] = '\0';
         return true;
      }
      while (i < limit && hdr[i] != '\n')
         ++i;
      if (i < limit)
         ++i;
   }
   return false;
}

static bool ws_extract_boundary(const char *ctype, char *out, size_t osz)
{
   const char *b = ctype;
   size_t      o = 0u;

   while (*b != '\0' && !ws_prefix_ci(b, "boundary=", 9u))
      ++b;
   if (*b == '\0')
      return false;
   b += 9u;

   if (*b == '"') {
      ++b;
      while (*b != '\0' && *b != '"') {
         if (o + 1u < osz)
            out[o++] = *b;
         ++b;
      }
   } else {
      while (*b != '\0' && *b != ';' && *b != ' '
             && *b != '\r' && *b != '\n') {
         if (o + 1u < osz)
            out[o++] = *b;
         ++b;
      }
   }
   out[o] = '\0';
   return o > 0u;
}

static bool ws_extract_filename(const char *parthdr, char *out, size_t osz)
{
   const char *f = parthdr;
   size_t      o = 0u;

   while (*f != '\0' && !ws_prefix_ci(f, "filename=", 9u))
      ++f;
   if (*f == '\0')
      return false;
   f += 9u;
   if (*f != '"')
      return false;
   ++f;
   while (*f != '\0' && *f != '"') {
      if (o + 1u < osz)
         out[o++] = *f;
      ++f;
   }
   out[o] = '\0';
   return true;
}

/* ------------------------------------------------------------------ */
/* HTTP Range parsing (RFC 9110 §14)                                   */
/* ------------------------------------------------------------------ */

typedef enum {
   WS_RANGE_NONE = 0,   /* no usable range - serve the whole file (200) */
   WS_RANGE_OK,         /* single satisfiable range - serve 206         */
   WS_RANGE_UNSAT       /* valid syntax but nothing satisfiable - 416   */
} ws_range_result_t;

/* Parse a Range header value against a resource of `size` bytes and
   return the byte window to serve in *start / *len.
   Only a SINGLE range is honoured: a multi-range request would need a
   multipart/byteranges body, which is not worth its complexity here, so
   it (like any malformed value) yields WS_RANGE_NONE and the caller
   serves the whole file - always a correct response per RFC 9110 §14.2
   ("a server MAY ignore the Range header field").  WS_RANGE_UNSAT is
   returned only for a syntactically valid range that selects no bytes,
   which the caller must answer with 416. */
static ws_range_result_t ws_parse_range(const char *value, uint32_t size,
                                        uint32_t *start, uint32_t *len)
{
   const char *p = value;
   bool     have_first = false;
   bool     have_last = false;
   /* Accumulate into 64 bits and stop growing once past 32: any
      first/last position >= 2^32 is beyond every FAT file size and just
      needs to compare as "huge", not be numerically exact. */
   uint64_t first = 0u;
   uint64_t last = 0u;

   while (*p == ' ' || *p == '\t')
      ++p;
   if (!ws_prefix_ci(p, "bytes", 5u))
      return WS_RANGE_NONE;
   p += 5;
   while (*p == ' ' || *p == '\t')
      ++p;
   if (*p != '=')
      return WS_RANGE_NONE;
   ++p;
   while (*p == ' ' || *p == '\t')
      ++p;

   if (*p >= '0' && *p <= '9') {
      have_first = true;
      for (; *p >= '0' && *p <= '9'; ++p) {
         if ((first >> 32) == 0u)
            first = first * 10u + (uint64_t)(*p - '0');
      }
   }
   while (*p == ' ' || *p == '\t')
      ++p;
   if (*p != '-')
      return WS_RANGE_NONE;
   ++p;
   while (*p == ' ' || *p == '\t')
      ++p;
   if (*p >= '0' && *p <= '9') {
      have_last = true;
      for (; *p >= '0' && *p <= '9'; ++p) {
         if ((last >> 32) == 0u)
            last = last * 10u + (uint64_t)(*p - '0');
      }
   }
   while (*p == ' ' || *p == '\t')
      ++p;
   if (*p != '\0')
      return WS_RANGE_NONE;      /* trailing junk or a multi-range list */

   if (!have_first) {
      /* suffix range "bytes=-N": the final N bytes */
      uint64_t n;
      if (!have_last || last == 0u || size == 0u)
         return (!have_last) ? WS_RANGE_NONE : WS_RANGE_UNSAT;
      n = (last > size) ? size : last;
      *start = size - (uint32_t)n;
      *len = (uint32_t)n;
      return WS_RANGE_OK;
   }
   if (first >= size)
      return WS_RANGE_UNSAT;     /* also catches size == 0 */
   if (have_last) {
      if (last < first)
         return WS_RANGE_NONE;   /* invalid per the RFC grammar: ignore */
      if (last > size - 1u)
         last = size - 1u;
      *start = (uint32_t)first;
      *len = (uint32_t)(last - first + 1u);
      return WS_RANGE_OK;
   }
   *start = (uint32_t)first;
   *len = size - (uint32_t)first;
   return WS_RANGE_OK;
}


/* ------------------------------------------------------------------ */
/* SD path helpers                                                     */
/* ------------------------------------------------------------------ */

static bool ws_digest_enabled(void);

/* config_private=1 with no web login set: the files config_private hides
   (Pi1MHz.cfg, WiFi.profile - the passwords) are not served, listed,
   replaced, copied, moved or removed.
   With a login every route already asks for it.  subtree: the folders that
   hold the file count too - a COPY, MOVE or DELETE of one takes it along.
   p is normalised (ws_normalize_path): one leading '/', no trailing one,
   no trailing dots or spaces. */
static bool ws_private_path(const char *p, bool subtree)
{
   if (!config_private() || ws_digest_enabled())
      return false;
   if (config_private_path(NULL, p))     /* Pi1MHz.cfg, WiFi.profile, copies, 8.3 aliases */
      return true;
   return subtree && (strcmp(p, "/") == 0 || strcasecmp(p, "/Pi1MHz") == 0);
}

/* A directory entry ws_private_path hides: name in folder dir */
static bool ws_private_child(const char *dir, const char *name)
{
   char full[WS_PATH_MAX];
   if (snprintf(full, sizeof full, "%s/%s", strcmp(dir, "/") == 0 ? "" : dir, name)
       >= (int)sizeof full)
      return false;
   return ws_private_path(full, false);
}

static bool ws_path_is_safe(const char *p)
{
   const char *s = p;
   while (*s != '\0') {
      if ((unsigned char)*s < 0x20u)
         return false;
      ++s;
   }
   if (ws_private_path(p, false))
      return false;
   s = p;
   while (*s != '\0') {
      const char *start = s;
      size_t      len;
      while (*s != '\0' && *s != '/')
         ++s;
      len = (size_t)(s - start);
      if (len == 2u && start[0] == '.' && start[1] == '.')
         return false;
      if (*s == '/')
         ++s;
   }
   return true;
}

/* Length of a name as FatFs looks it up: create_name drops trailing dots
   and spaces, so "scsi0.dat. " opens "scsi0.dat".  A name made of nothing
   but dots and spaces keeps its length - FatFs refuses it outright (bar "."
   and "..", which the callers deal with), so it cannot alias a real file. */
static size_t ws_fat_name_len(const char *name, size_t len)
{
   size_t n = len;
   while (n > 0u && (name[n - 1u] == '.' || name[n - 1u] == ' '))
      --n;
   return (n == 0u) ? len : n;
}

/* Normalise a decoded path: force a leading '/', collapse repeated
   slashes, drop a trailing slash (except for the root). */
static void ws_normalize_path(const char *raw, char *out, size_t osz)
{
   size_t o = 0u;
   size_t r, w;
   const char *s;

   if (raw == NULL || raw[0] == '\0') {
      strlcpy(out, "/", osz);
      return;
   }
   if (raw[0] != '/' && raw[0] != '\\' && o + 1u < osz)
      out[o++] = '/';
   for (s = raw; *s != '\0'; ++s) {
      /* FatFs accepts a backslash as a separator and resolves a "." segment,
         but the Beeb LUN interlock is a literal '/'-based string compare
         against the path we are about to open.  Anything FatFs would treat as
         a separator has to become one here, before that comparison, or a
         request like /BeebSCSI0%5Cscsi0.dat opens the running LUN image
         without ever taking the lock - and the PUT finish path then unlinks
         it while BeebSCSI holds an open handle and a cluster map. */
      char ch = (*s == '\\') ? '/' : *s;

      if (ch == '/' && o > 0u && out[o - 1u] == '/')
         continue;
      /* Drop a "." segment: FatFs resolves it to the same directory, so it
         is another spelling the interlock would not recognise. */
      if (ch == '.' && o > 0u && out[o - 1u] == '/'
          && (s[1] == '\0' || s[1] == '/' || s[1] == '\\'))
         continue;
      if (o + 1u < osz)
         out[o++] = ch;
   }
   /* Trailing dots and spaces are another spelling of the same name:
      "/BeebSCSI0./scsi0.dat" opens the running LUN image, but no interlock
      string-compares it equal to "/BeebSCSI0/scsi0.dat".  Strip them per
      segment, exactly as FatFs will. */
   for (r = w = 0u; r < o; ) {
      size_t start = r;
      size_t len;
      while (r < o && out[r] != '/')
         ++r;
      len = ws_fat_name_len(out + start, r - start);
      memmove(out + w, out + start, len);
      w += len;
      if (r < o)
         out[w++] = out[r++];            /* the '/' */
   }
   o = w;
   out[o] = '\0';
   while (o > 1u && out[o - 1u] == '/')
      out[--o] = '\0';
   if (o == 0u)
      strlcpy(out, "/", osz);
}

/* FatFs also opens a name by its 8.3 alias: "/BEEBSC~1/scsi0.dat" is LUN
   0's image, yet no interlock string-compares it equal to
   "/BeebSCSI0/scsi0.dat".  Every generated alias holds a '~', so rewrite
   each segment that has one to the long name FatFs stores for it, looked
   up against the already-resolved parent.  A segment that does not exist
   (a file about to be created) is left as it is.  No SD work unless the
   path holds a '~'.  Takes a normalised path; false if the long form does
   not fit in sz. */
static bool ws_resolve_aliases(char *path, size_t sz)
{
   size_t i = 0u;

   if (strchr(path, '~') == NULL)
      return true;
   while (path[i] != '\0') {
      size_t  start, end, flen, tail;
      char    saved;
      FILINFO fno;

      while (path[i] == '/')
         ++i;
      start = i;
      while (path[i] != '\0' && path[i] != '/')
         ++i;
      end = i;
      if (memchr(path + start, '~', end - start) == NULL)
         continue;
      saved = path[end];
      path[end] = '\0';                 /* stat just the prefix */
      if (f_stat(path, &fno) != FR_OK) {
         path[end] = saved;
         continue;
      }
      path[end] = saved;
      flen = strlen(fno.fname);
      tail = strlen(path + end) + 1u;   /* the rest, with its NUL */
      if (start + flen + tail > sz)
         return false;
      memmove(path + start + flen, path + end, tail);
      memcpy(path + start, fno.fname, flen);
      i = start + flen;
   }
   return true;
}

static void ws_parent_path(const char *sdpath, char *out, size_t osz)
{
   char *slash;
   strlcpy(out, sdpath, osz);
   slash = strrchr(out, '/');
   if (slash == out)
      out[1] = '\0';            /* "/x" -> "/" */
   else if (slash != NULL)
      *slash = '\0';            /* "/a/b" -> "/a" */
   else
      strlcpy(out, "/", osz);
}

/* A path is busy while the Beeb holds it open either as a started SCSI
   LUN image or through the FAT service (MMFS disc images, BEEB.MMB) -
   or when it is a directory containing such a file.  The advice differs
   per filing system, so the shared message names both. */
#define WS_BUSY_MSG "That file is in use by the Beeb - release it first " \
                    "(*BYE in ADFS; close it or CTRL-BREAK in MMFS)."
/* The upload form's refusal to replace a folder (WebDAV PUT's 409). */
#define WS_UP_DIR_MSG "Cannot upload over an existing folder."
static bool ws_is_root(const char *p)
{
   return p[0] == '/' && p[1] == '\0';
}

/* ------------------------------------------------------------------ */
/* Cross-site requests                                                 */
/* ------------------------------------------------------------------ */

/* True if a Host value names this Pi: its IPv4 address, or its hostname
   bare (NetBIOS) or as <hostname>.local (mDNS, which advertises any '.' in
   it as '-'), each with an optional :port.  Nothing else - in particular
   not <hostname>.<some domain>, a name anyone can register. */
static bool ws_host_is_ours(const char *host, const char *my_ip,
                            const char *my_name)
{
   const char *colon = strrchr(host, ':');
   size_t      hlen  = (colon != NULL) ? (size_t)(colon - host) : strlen(host);
   size_t      nlen  = strlen(my_name);
   size_t      i;

   if (colon != NULL) {
      if (colon[1] == '\0')
         return false;
      for (i = 1u; colon[i] != '\0'; i++)
         if (colon[i] < '0' || colon[i] > '9')
            return false;
   }
   if (hlen == 0u)
      return false;
   if (hlen == strlen(my_ip) && strncmp(host, my_ip, hlen) == 0)
      return true;
   if (hlen == nlen && strncasecmp(host, my_name, nlen) == 0)
      return true;
   if (hlen == nlen + 6u && strncasecmp(host + nlen, ".local", 6u) == 0) {
      for (i = 0u; i < nlen; i++)
         if (ws_lc(host[i]) != ws_lc((my_name[i] == '.') ? '-' : my_name[i]))
            return false;
      return true;
   }
   return false;
}

/* True if a browser sent this request for a page from another site.  With
   no credentials configured (the default) any page the user has open could
   otherwise POST a kernel.now (a chain-boot) or /reboot here, or overwrite
   a disc image - and with credentials the browser may attach its cached
   ones.  A request with neither Sec-Fetch-Site nor Origin is not from a web
   page - curl, WebDAV clients - and passes.  A browser's must:
   - be addressed to one of the Pi's own names (ws_host_is_ours).  Without
     this, DNS rebinding works: a page on attacker.example whose name is
     re-pointed at the Pi is same-origin with it, and its Origin and Host
     agree;
   - say Sec-Fetch-Site same-origin, or none (a typed URL or bookmark).
     The browser sets it and page script cannot forge it;
   - failing that (an older browser), carry an Origin naming the Host
     ("null", from a sandboxed frame or a file: page, never does). */
static bool ws_cross_site(const char *hdr, size_t limit,
                          const char *my_ip, const char *my_name)
{
   char        site[24];
   char        origin[128];
   char        host[128];
   const char *o = origin;
   bool        have_site = ws_find_header(hdr, limit, "Sec-Fetch-Site",
                                          site, sizeof site);
   bool        have_origin = ws_find_header(hdr, limit, "Origin",
                                            origin, sizeof origin);

   if (!have_site && !have_origin)
      return false;
   /* ws_find_header truncates silently: a cut value proves nothing. */
   if (!ws_find_header(hdr, limit, "Host", host, sizeof host)
       || strlen(host) + 2u > sizeof host
       || !ws_host_is_ours(host, my_ip, my_name))
      return true;
   if (have_site)
      return strcasecmp(site, "same-origin") != 0
          && strcasecmp(site, "none") != 0;
   if (ws_prefix_ci_str(o, "http://"))
      o += 7;
   else if (ws_prefix_ci_str(o, "https://"))
      o += 8;
   else
      return true;
   if (strlen(origin) + 2u > sizeof origin)
      return true;
   return strcasecmp(o, host) != 0;
}

/* The request-forgery gate: true if process_request must refuse this
   request (403, and close) before anything acts on it.  Reads are exempt -
   another site's page cannot see the answer - except /udpblast, a GET that
   acts (an <img src=/udpblast?...&mb=1024> would start a gigabyte of UDP). */
static bool ws_forgery_refused(const char *method, const char *path,
                               const char *hdr, size_t limit,
                               const char *my_ip, const char *my_name)
{
   bool reads = strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0
             || strcmp(method, "OPTIONS") == 0
             || strcmp(method, "PROPFIND") == 0;

   if (reads && strcmp(path, "/udpblast") != 0)
      return false;
   return ws_cross_site(hdr, limit, my_ip, my_name);
}

#define WS_CROSS_SITE_MSG "Refused: another web site's page asked for this. " \
                          "Use the Pi1MHz pages themselves, at the Pi's IP " \
                          "address, its hostname or hostname.local."

/* ------------------------------------------------------------------ */
/* Digest authentication (RFC 2617, qop=auth, MD5)                     */
/* ------------------------------------------------------------------ */

/* True if Pi1MHz.cfg set both webdav_user and webdav_password.
   Auth is enforced on every route only in that case; otherwise the
   webserver behaves as the legacy unauthenticated file browser. */
static bool ws_digest_enabled(void)
{
   const wifi_config_t *cfg = wifi_get_config();

   return cfg != NULL
       && cfg->webdav_user[0]     != '\0'
       && cfg->webdav_password[0] != '\0';
}

/* Fill the secret from the hardware RNG; true if every word came from it.
   The timer and the chip MAC alone are predictable - the timer at boot to a
   few hundred ms, the MAC is printed on the board's network traffic - so an
   attacker who could time the first 401 challenge could search the whole
   secret offline.  hwrng_start runs in webserver_init, so the generator's
   warm-up is long over by the first challenge; a word it cannot give within
   WS_RNG_WAIT_US (warm-up not over, or a stopped generator) falls back to
   the old timer and MAC mix for that word, and the caller asks again at
   the next refresh, up to WS_SECRET_TRIES times.  Re-seeding is harmless:
   an issued nonce is checked against the stored string, not recomputed. */
#define WS_RNG_WAIT_US 1000u
static bool ws_seed_secret(void)
{
   uint8_t  mac[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
   uint32_t fallback;
   bool     all_rng = true;

   (void)sdio_runtime_get_chip_mac(mac);
   fallback = ((uint32_t)mac[0] <<  0)
            | ((uint32_t)mac[1] <<  8)
            | ((uint32_t)mac[2] << 16)
            | ((uint32_t)mac[3] << 24);
   fallback ^= ((uint32_t)mac[4] <<  0) | ((uint32_t)mac[5] << 16);
   fallback ^= 0xA5A5A5A5u;

   for (uint32_t i = 0u; i < WS_SECRET_WORDS; i++) {
      uint32_t w;
      if (hwrng_word(&w, WS_RNG_WAIT_US) != 0) {
         w = fallback ^ RPI_GetSystemTime() ^ (i * 0x9E3779B9u);
         all_rng = false;
      }
      g_ws_nonce_secret[i] = w;
   }
   return all_rng;
}

static void ws_digest_refresh_nonce(void)
{
   uint32_t now;
   const void *parts[3] = { &now, g_ws_nonce_secret, &g_ws_nonce_counter };
   size_t      lens[3]  = { sizeof now, sizeof g_ws_nonce_secret,
                            sizeof g_ws_nonce_counter };

   now = RPI_GetSystemTime();

   if (!g_ws_nonce_secret_initialised && g_ws_nonce_secret_tries < WS_SECRET_TRIES) {
      g_ws_nonce_secret_tries++;
      g_ws_nonce_secret_initialised = ws_seed_secret();
   }

   if (g_ws_nonce[0] != '\0'
       && (now - g_ws_nonce_issued_us) < WS_NONCE_MAX_AGE_US)
      return;

   ++g_ws_nonce_counter;
   md5_hex_cat(g_ws_nonce, parts, lens, 3u);
   g_ws_nonce[MD5_HEX_LEN] = '\0';
   g_ws_nonce_issued_us = now;
}

/* True if the supplied nonce is the current one AND was issued less than
   WS_NONCE_MAX_AGE_US ago.  A non-current-but-recent nonce is treated as
   stale (caller signals stale=true in the challenge so the client
   transparently re-authenticates). */
static bool ws_digest_nonce_current(const char *nonce)
{
   uint32_t now;

   if (nonce == NULL || g_ws_nonce[0] == '\0')
      return false;
   if (strcmp(nonce, g_ws_nonce) != 0)
      return false;

   now = RPI_GetSystemTime();
   return (now - g_ws_nonce_issued_us) < WS_NONCE_MAX_AGE_US;
}

/* Extract a quoted or token value for `key` from a digest Authorization
   header.  Returns true and writes into out[] (NUL-terminated) when
   found.  The parser is intentionally tolerant: it accepts
   key=value, key="value", and the various whitespace + comma layouts
   browsers actually emit. */
static bool ws_digest_field(const char *hdr, const char *key,
                            char *out, size_t out_sz)
{
   size_t keylen = strlen(key);
   const char *p = hdr;

   while (*p != '\0') {
      while (*p == ' ' || *p == '\t' || *p == ',')
         ++p;
      if (*p == '\0')
         break;
      if (ws_prefix_ci(p, key, keylen) && p[keylen] == '=') {
         p += keylen + 1u;
         size_t o = 0u;
         if (*p == '"') {
            ++p;
            while (*p != '\0' && *p != '"') {
               if (o + 1u < out_sz)
                  out[o++] = *p;
               ++p;
            }
            if (*p == '"')
               // cppcheck-suppress unreadVariable
               ++p;
         } else {
            while (*p != '\0' && *p != ',' && *p != ' ' && *p != '\t') {
               if (o + 1u < out_sz)
                  out[o++] = *p;
               ++p;
            }
         }
         out[o] = '\0';
         return true;
      }
      /* skip this key=... pair */
      while (*p != '\0' && *p != ',') {
         if (*p == '"') {
            ++p;
            while (*p != '\0' && *p != '"')
               ++p;
            if (*p == '"')
               ++p;
         } else {
            ++p;
         }
      }
   }
   return false;
}

/* Build the HA1 = MD5(user:realm:password) hex string. */
static void ws_digest_compute_ha1(md5_hex_t ha1)
{
   const wifi_config_t *cfg = wifi_get_config();
   const void *parts[5];
   size_t      lens[5];

   parts[0] = cfg->webdav_user;     lens[0] = strlen(cfg->webdav_user);
   parts[1] = ":";                  lens[1] = 1u;
   parts[2] = cfg->webdav_realm;    lens[2] = strlen(cfg->webdav_realm);
   parts[3] = ":";                  lens[3] = 1u;
   parts[4] = cfg->webdav_password; lens[4] = strlen(cfg->webdav_password);

   md5_hex_cat(ha1, parts, lens, 5);
}

/* Build HA2 = MD5(method:uri). */
static void ws_digest_compute_ha2(md5_hex_t ha2,
                                  const char *method, const char *uri)
{
   const void *parts[3];
   size_t      lens[3];

   parts[0] = method; lens[0] = strlen(method);
   parts[1] = ":";    lens[1] = 1u;
   parts[2] = uri;    lens[2] = strlen(uri);

   md5_hex_cat(ha2, parts, lens, 3);
}

/* Build the expected response hash (qop=auth flavour):
   MD5(HA1:nonce:nc:cnonce:qop:HA2). */
static void ws_digest_compute_response(md5_hex_t response,
                                       const char *ha1, const char *nonce,
                                       const char *nc, const char *cnonce,
                                       const char *qop, const char *ha2)
{
   const void *parts[11];
   size_t      lens[11];

   parts[ 0] = ha1;    lens[ 0] = MD5_HEX_LEN;
   parts[ 1] = ":";    lens[ 1] = 1u;
   parts[ 2] = nonce;  lens[ 2] = strlen(nonce);
   parts[ 3] = ":";    lens[ 3] = 1u;
   parts[ 4] = nc;     lens[ 4] = strlen(nc);
   parts[ 5] = ":";    lens[ 5] = 1u;
   parts[ 6] = cnonce; lens[ 6] = strlen(cnonce);
   parts[ 7] = ":";    lens[ 7] = 1u;
   parts[ 8] = qop;    lens[ 8] = strlen(qop);
   parts[ 9] = ":";    lens[ 9] = 1u;
   parts[10] = ha2;    lens[10] = MD5_HEX_LEN;

   md5_hex_cat(response, parts, lens, 11);
}

/* Build the RFC-2069 (qop-absent) response hash: MD5(HA1:nonce:HA2).
   Some HTTP clients (older curl, some library defaults) still send no
   qop; we accept both forms. */
static void ws_digest_compute_response_legacy(md5_hex_t response,
                                              const char *ha1,
                                              const char *nonce,
                                              const char *ha2)
{
   const void *parts[5];
   size_t      lens[5];

   parts[0] = ha1;   lens[0] = MD5_HEX_LEN;
   parts[1] = ":";   lens[1] = 1u;
   parts[2] = nonce; lens[2] = strlen(nonce);
   parts[3] = ":";   lens[3] = 1u;
   parts[4] = ha2;   lens[4] = MD5_HEX_LEN;

   md5_hex_cat(response, parts, lens, 5);
}

/* Compare two MD5 hex strings case-insensitively.  Reject up front
   if received_hex is not exactly MD5_HEX_LEN characters - this makes
   the byte-compare loop a fixed MD5_HEX_LEN iterations whose runtime
   does not depend on which bytes differ, which is the meaningful
   property for digest auth (timing leaks of the matched-prefix length
   would let an attacker incrementally guess a valid response).  We
   do NOT claim true constant-time at the strlen prefix - on this
   platform with no shared cache and a single-threaded poll loop the
   timing budget for an attacker is generous regardless - but the OR
   fold over all MD5_HEX_LEN bytes is honest about its intent.

   `expected_hex` is the locally-computed digest from md5_hex_cat
   (exactly MD5_HEX_LEN chars, NOT NUL-terminated - reading the index
   MD5_HEX_LEN slot would be a buffer overread).  `received_hex` is
   the value pulled out of the client's Authorization header (always
   NUL-terminated by ws_digest_field); we require it to be exactly
   MD5_HEX_LEN chars long. */
static bool ws_hex_eq_ci(const md5_hex_t expected_hex,
                         const char *received_hex)
{
   unsigned int diff = 0u;
   size_t i;

   /* Length check first - explicit, not folded into the loop - so the
      compare body is always exactly MD5_HEX_LEN iterations and never
      reaches past either buffer. */
   if (strlen(received_hex) != MD5_HEX_LEN)
      return false;

   for (i = 0u; i < MD5_HEX_LEN; ++i) {
      diff |= (unsigned int)((unsigned char)ws_lc((unsigned char)expected_hex[i])
                           ^ (unsigned char)ws_lc((unsigned char)received_hex[i]));
   }
   return diff == 0u;
}

typedef enum {
   WS_AUTH_OK = 0,         /* credentials matched                       */
   WS_AUTH_REQUIRED,       /* no/invalid Authorization, send challenge  */
   WS_AUTH_STALE           /* hash OK but nonce expired, send stale=true*/
} ws_auth_status_t;

/* RFC 7616 §3.4.6: the `uri` in the Authorization header is part of what the
   response hash covers, so the server has to check it against the actual
   request-target. Without that, HA2 is computed from whatever the client
   claims, the hash matches, and the request is then served against a
   different target - so one captured header authorises that method across the
   whole namespace until the nonce rolls.

   `path` has already had its query trimmed off, so accept either form; also
   tolerate the absolute form (http://host/path) that RFC 9112 §3.2.2 allows a
   client to send. Anything else re-challenges, which is the safe direction. */
static bool ws_digest_uri_matches(const char *field_uri, const char *path,
                                  const char *query)
{
   size_t path_len;

   if (field_uri == NULL || path == NULL)
      return false;

   /* absolute-form: skip scheme://authority, leaving the abs_path */
   {
      const char *scheme = strstr(field_uri, "://");
      if (scheme != NULL) {
         const char *slash = strchr(scheme + 3, '/');
         field_uri = (slash != NULL) ? slash : "/";
      }
   }

   path_len = strlen(path);
   if (strncmp(field_uri, path, path_len) != 0)
      return false;

   if (field_uri[path_len] == '\0')
      return true;                       /* client omitted the query */
   if (field_uri[path_len] != '?' || query == NULL)
      return false;
   return strcmp(field_uri + path_len + 1u, query) == 0;
}

static ws_auth_status_t ws_digest_verify(const char *method,
                                         const char *req_path,
                                         const char *req_query,
                                         const char *header_block,
                                         size_t header_limit)
{
   char authz[640];
   char field_nonce[MD5_HEX_LEN + 1];
   char field_response[MD5_HEX_LEN + 1];
   /* nc is hashed into the response but not tracked, so there is no
      replay check: within a nonce's lifetime (WS_NONCE_MAX_AGE_US) a
      captured request can be resent verbatim.  Refusing an nc no higher
      than the last one seen would close that for one shared nonce at the
      cost of a counter - but a client running several connections at once
      may send its nc values out of order, so a safe version needs a window
      of recently seen values rather than a single high-water mark. */
   char field_nc_seen[16] = { 0 };
   bool have_qop = false;
   const wifi_config_t *cfg = wifi_get_config();
   md5_hex_t ha2;
   md5_hex_t expected;

   if (!ws_find_header(header_block, header_limit, "Authorization",
                       authz, sizeof authz))
      return WS_AUTH_REQUIRED;

   if (!ws_prefix_ci_str(authz, "Digest "))
      return WS_AUTH_REQUIRED;

   /* Step past the "Digest " scheme prefix BEFORE handing the buffer to
      ws_digest_field.  The parser walks key=value pairs separated by
      commas; without this skip, its first iteration treats the bare
      "Digest" token + the first pair (e.g. Digest username="Pi1MHz") as
      a single value because there's no comma between them, and the
      username key is then never matched.  The HTTP-header parsing
      guarantees ws_find_header trims leading whitespace, so authz
      begins exactly with "Digest " (7 bytes) and an additional
      whitespace skip handles servers that might send "Digest  " etc. */
   {
      char         field_username[WIFI_WEBDAV_USER_MAX_LEN + 1];
      char         field_realm[WIFI_WEBDAV_REALM_MAX_LEN + 1];
      char         field_uri[WS_PATH_MAX];
      char         field_qop[16];
      md5_hex_t    ha1;
      const char *fields = authz + 7;            /* past "Digest " */
      while (*fields == ' ' || *fields == '\t')
         ++fields;

      /* Required fields */
      if (!ws_digest_field(fields, "username", field_username, sizeof field_username)
          || !ws_digest_field(fields, "nonce",    field_nonce,    sizeof field_nonce)
          || !ws_digest_field(fields, "uri",      field_uri,      sizeof field_uri)
          || !ws_digest_field(fields, "response", field_response, sizeof field_response))
         return WS_AUTH_REQUIRED;

      /* Optional realm: if present must match ours, but we don't require it. */
      if (ws_digest_field(fields, "realm", field_realm, sizeof field_realm)) {
         if (strcmp(field_realm, cfg->webdav_realm) != 0)
            return WS_AUTH_REQUIRED;
      }

      if (strcmp(field_username, cfg->webdav_user) != 0)
         return WS_AUTH_REQUIRED;

      /* Bind the credential to this request-target before it is hashed in. */
      if (!ws_digest_uri_matches(field_uri, req_path, req_query))
         return WS_AUTH_REQUIRED;

      ws_digest_compute_ha1(ha1);
      ws_digest_compute_ha2(ha2, method, field_uri);

      have_qop = ws_digest_field(fields, "qop", field_qop, sizeof field_qop)
              && field_qop[0] != '\0';

      if (have_qop) {
         char field_cnonce[64];
         if (!ws_digest_field(fields, "nc",     field_nc_seen, sizeof field_nc_seen)
             || !ws_digest_field(fields, "cnonce", field_cnonce, sizeof field_cnonce))
            return WS_AUTH_REQUIRED;
         ws_digest_compute_response(expected, ha1, field_nonce,
                                    field_nc_seen, field_cnonce, field_qop, ha2);
      } else {
         ws_digest_compute_response_legacy(expected, ha1, field_nonce, ha2);
      }
   }

   if (!ws_hex_eq_ci(expected, field_response))
      return WS_AUTH_REQUIRED;

   /* The hash matched, but the nonce may be too old.  Tell the client
      to repeat with the freshly issued one. */
   if (!ws_digest_nonce_current(field_nonce))
      return WS_AUTH_STALE;


   return WS_AUTH_OK;
}

/* Build a WWW-Authenticate digest challenge into `out`.  Caller will
   wedge this into a 401 response.  Returns the number of bytes
   written (always < out_sz). */
static size_t ws_digest_build_challenge(char *out, size_t out_sz, bool stale)
{
   const wifi_config_t *cfg = wifi_get_config();
   int n;

   ws_digest_refresh_nonce();

   n = snprintf(out, out_sz,
                "WWW-Authenticate: Digest realm=\"%s\", qop=\"auth\", "
                "algorithm=MD5, nonce=\"%s\"%s\r\n",
                cfg->webdav_realm, g_ws_nonce, stale ? ", stale=true" : "");
   if (n < 0 || (size_t)n >= out_sz)
      return 0u;
   return (size_t)n;
}

/* ------------------------------------------------------------------ */
/* Forward declarations                                                */
/* ------------------------------------------------------------------ */

/* conn_close / conn_pump return true if the connection was torn down
   via tcp_abort() rather than tcp_close().  lwIP's raw-API contract
   requires any callback that calls tcp_abort to return ERR_ABRT, so
   ws_sent / ws_poll propagate this up. */
static bool conn_close(ws_conn_t *c, bool abort_conn);
static bool conn_pump(ws_conn_t *c);
static void upload_discard_temp(ws_conn_t *c);
static void copy_discard_temp(ws_conn_t *c);
static bool conn_consume(ws_conn_t *c, const uint8_t *data, size_t len);
static void conn_reset_for_next_request(ws_conn_t *c);
static bool process_request(ws_conn_t *c, int body_at);
static bool upload_consume(ws_conn_t *c, const uint8_t *data, size_t len);
/* WebDAV body-consumer + the SD-file fallback used by the GET path. */
static bool dav_put_consume(ws_conn_t *c, const uint8_t *data, size_t len);
static bool start_download(ws_conn_t *c, const char *sdpath);

/* ------------------------------------------------------------------ */
/* HTML page scaffolding                                               */
/* ------------------------------------------------------------------ */

static void page_open(ws_strbuf_t *b, const char *title)
{
   sb_puts(b,
      "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
      "<title>");
   sb_html(b, title);
   sb_puts(b,
      "</title><style>"
      ":root{color-scheme:light dark}"
      "body{font-family:-apple-system,Segoe UI,Roboto,sans-serif;margin:0;"
      "background:#f4f4f6;color:#1d1d1f}"
      "header{background:#1d1d2e;color:#fff;padding:14px 20px;font-size:18px;"
      "font-weight:600}"
      "header a{color:#9db8ff;text-decoration:none;font-size:14px;"
      "font-weight:400;margin-left:14px}"
      "main{max-width:880px;margin:0 auto;padding:20px}"
      "h1{font-size:20px;margin:0 0 14px;word-break:break-all}"
      "a{color:#2c5fd6}"
      "table{width:100%;border-collapse:collapse;background:#fff;"
      "border-radius:8px;overflow:hidden}"
      "th,td{text-align:left;padding:9px 12px;border-bottom:1px solid #e6e6ea;"
      "font-size:14px}"
      "th{background:#ececf0}"
      "tr:last-child td{border-bottom:none}"
      "td.r,th.r{text-align:right;color:#666;white-space:nowrap}"
      ".card{background:#fff;border-radius:8px;padding:16px;margin-bottom:16px}"
      ".err{color:#c0271a}"
      ".muted{color:#777;font-size:13px}"
      "input[type=submit]{background:#2c5fd6;color:#fff;border:0;"
      "border-radius:6px;padding:8px 16px;font-size:14px;cursor:pointer}"
      /* Dark theme, following the browser / OS setting.  Kept to the
         same accent colours as the light palette; the header is
         already dark so only its shade changes. */
      "@media (prefers-color-scheme:dark){"
      "body{background:#17171c;color:#e4e4e8}"
      "header{background:#0e0e16}"
      "a{color:#7da2ff}"
      "table,.card{background:#1f1f26}"
      "th{background:#2a2a33}"
      "th,td{border-bottom-color:#33333c}"
      "td.r,th.r{color:#9a9aa5}"
      ".err{color:#ff6b5e}"
      ".muted{color:#9a9aa5}"
      "}"
      "</style></head><body><header>");
   /* The configured network name, so several Pi1MHz on one network can be
      told apart; wifi.c defaults it to "Pi1MHz". */
   sb_html(b, wifi_get_config()->hostname[0] != '\0'
              ? wifi_get_config()->hostname : "Pi1MHz");
   sb_puts(b,
      "<a href=\"/\">Home</a><a href=\"/files/\">Files</a>"
      "<a href=\"/framebuffer\">Screen</a><a href=\"/status\">Status</a>"
      "</header><main>");
}

static void page_close(ws_strbuf_t *b)
{
   sb_puts(b, "</main></body></html>");
}

/* Append the "/files..." URL for an SD directory path. */
static void append_files_url(ws_strbuf_t *b, const char *sdpath)
{
   sb_puts(b, "/files");
   if (ws_is_root(sdpath))
      sb_putc(b, '/');
   else
      sb_urlpath(b, sdpath);
}

/* An iovar readback for the status page: the value, or why it is missing
   (-1 = the chip never answered, -2 = it refused the read). */
static void ws_iovar_text(char *out, size_t len, int32_t value)
{
   if (value >= 0)
      snprintf(out, len, "%ld", (long)value);
   else
      snprintf(out, len, "%s", (value == -2) ? "refused" : "unread");
}

static void table_row(ws_strbuf_t *b, const char *label, const char *value)
{
   sb_puts(b, "<tr><th>");
   sb_html(b, label);
   sb_puts(b, "</th><td>");
   sb_html(b, value);
   sb_puts(b, "</td></tr>");
}

/* ------------------------------------------------------------------ */
/* Connection lifecycle                                                */
/* ------------------------------------------------------------------ */

/* The kernel.now image being gathered, if any, goes: the request it belonged
   to is over.  Left behind, it would take the next PUT or upload body on a
   kept-alive connection for a kernel image - and chain-boot into it. */
static void kn_discard(ws_conn_t *c)
{
   free(c->kn_buf);
   c->kn_buf = NULL;
   c->kn_len = 0u;
   c->kn_cap = 0u;
}

/* Let go of everything a request holds: open files (dropping any ".part"
   temp, never the real target), the COPY slot, the kernel.now buffer and the
   queued response.  The pcb and the conn itself are the caller's.  This is
   the one copy for all three ways a request ends - conn_close, ws_err (lwIP's
   RST / fatal-error path, which never reaches conn_close) and
   conn_reset_for_next_request (keep-alive) - which used to be three
   hand-kept copies; the one that forgot kn_buf let the next request on the
   connection become a chain-boot. */
static void conn_release_resources(ws_conn_t *c)
{
   ws_bbc_wait_release(c);
   if (c->dl_open) {
      f_close(&c->dl_file);
      c->dl_open = false;
   }
   if (c->up_file_open) {
      f_close(&c->write_file.up);
      c->up_file_open = false;
   }
   upload_discard_temp(c);   /* mid-upload teardown: drop the .part, keep target */
   if (c->dav_put_open) {
      f_close(&c->write_file.dav);
      c->dav_put_open = false;
      /* Torn down mid-PUT - on ws_err that is exactly what an aborted upload
         or a flaky link produces: discard the partial temp file so the SD
         card does not accumulate "<name>.part" droppings.  The final target
         was deliberately not touched until the body completed
         (dav_put_finish's f_rename), so the user's previous file - if any -
         is intact. */
      if (c->dav_put_tmppath[0] != '\0')
         (void)f_unlink(c->dav_put_tmppath);
   }
   if (c->copy_src_open) {
      f_close(&c->copy_src);
      c->copy_src_open = false;
   }
   if (c->copy_dst_open) {
      f_close(&c->copy_dst);
      c->copy_dst_open = false;
      /* Mid-COPY teardown: drop the ".part", keep the destination. */
      copy_discard_temp(c);
   }
   /* Clear the active-COPY slot if we were the one holding it: a
      timeout / client-disconnect mid-COPY must release the slot so
      the next COPY request isn't rejected with 503 forever. */
   ws_copy_slot_release(c);
   kn_discard(c);
   /* Every tcp_write copies (TCP_WRITE_FLAG_COPY), so lwIP never points
      into out and it can go before the pcb does. */
   free(c->out);
   c->out = NULL;
   c->out_len = 0u;
   c->out_sent = 0u;
}

static bool conn_close(ws_conn_t *c, bool abort_conn)
{
   bool aborted = false;

   if (c == NULL)
      return false;

   if (c->dav_put_open && wifi_debug_enabled())
      wifi_debug_printf("PUT: conn_close mid-PUT (dav_remaining=%lu target='%s')\n",
                        (unsigned long)c->dav_remaining, c->dav_put_target);
   conn_release_resources(c);
   ws_live_remove(c);

   if (c->pcb != NULL) {
      struct tcp_pcb *pcb = c->pcb;
      c->pcb = NULL;
      tcp_arg(pcb, NULL);
      tcp_recv(pcb, NULL);
      tcp_sent(pcb, NULL);
      tcp_poll(pcb, NULL, 0);
      tcp_err(pcb, NULL);
      if (abort_conn) {
         tcp_abort(pcb);
         aborted = true;
      } else if (tcp_close(pcb) != ERR_OK) {
         tcp_abort(pcb);
         aborted = true;
      }
   }

   free(c);
   return aborted;
}

/* Convert one framebuffer scanline into a 24-bit bottom-up BMP row.
   bmp_row 0 is the bottom of the image; framebuffer memory is top-down,
   so it maps to framebuffer row (height - 1 - bmp_row).  Exactly
   row_padded bytes are written (BGR pixels followed by zero padding). */
static void fb_render_row(const framebuffer_export_info_t *info,
                          uint32_t bmp_row, uint8_t *dst, uint32_t row_padded)
{
   const uint8_t *fb  = (const uint8_t *)(uintptr_t)info->address;
   const uint8_t *src = fb + (size_t)(info->height - 1u - bmp_row)
                             * info->pitch;
   uint32_t x;

   for (x = 0u; x < info->width; ++x) {
      uint8_t cr;
      uint8_t cg;
      uint8_t cb;

      if (info->bits_per_pixel == 8u) {
         uint32_t e = screen_get_palette_entry(src[x]);   /* 0x00RRGGBB */
         cr = (uint8_t)((e >> 16) & 0xFFu);
         cg = (uint8_t)((e >> 8) & 0xFFu);
         cb = (uint8_t)(e & 0xFFu);
      } else if (info->bits_per_pixel == 16u) {
         uint32_t v  = (uint32_t)src[x * 2u]
                     | ((uint32_t)src[x * 2u + 1u] << 8);
         uint32_t r5 = (v >> 11) & 0x1Fu;
         uint32_t g6 = (v >> 5) & 0x3Fu;
         uint32_t b5 = v & 0x1Fu;
         cr = (uint8_t)((r5 << 3) | (r5 >> 2));
         cg = (uint8_t)((g6 << 2) | (g6 >> 4));
         cb = (uint8_t)((b5 << 3) | (b5 >> 2));
      } else {
         cr = src[x * 4u];
         cg = src[x * 4u + 1u];
         cb = src[x * 4u + 2u];
      }

      dst[x * 3u]      = cb;
      dst[x * 3u + 1u] = cg;
      dst[x * 3u + 2u] = cr;
   }

   for (x = info->width * 3u; x < row_padded; ++x)
      dst[x] = 0u;
}

static bool conn_pump(ws_conn_t *c)
{
   err_t err = ERR_OK;

   if (c == NULL || c->pcb == NULL)
      return false;

   /* HEAD gets the header block only.  Every in-memory response (error
      pages, listings, /status, the BMP header of /framebuffer.bmp) is built
      whole, body included, so cut it at the blank line before the first
      byte goes out: a body sent after a HEAD's headers is read by a
      keep-alive client as the start of its next response. */
   if (c->is_head && c->out != NULL && c->out_sent == 0u) {
      int eoh = ws_find_header_end(c->out, c->out_len);
      if (eoh > 0)
         c->out_len = (size_t)eoh;
   }

   /* in-memory portion (HTML body, or the HTTP header of a download) */
   /* lwip_tcp_write_some settles for one segment when the heap is short:
      its comment says why that matters with several downloads at once.
      Any progress at all re-arms the idle watchdog (ws_sent clears
      poll_count). */
   while (c->out != NULL && c->out_sent < c->out_len) {
      u16_t  wrote = 0u;
      err = lwip_tcp_write_some(c->pcb, c->out + c->out_sent,
                                c->out_len - c->out_sent, &wrote);
      if (err != ERR_OK || wrote == 0u)
         break;
      c->out_sent += wrote;
      c->bytes_queued += (uint32_t)wrote;
   }

   /* file body - skipped entirely for HEAD requests; the matching
      file_done condition below treats CONN_SEND_FILE + is_head as
      "nothing more to produce" so the connection closes after the
      headers have been ACKed. */
   if (err == ERR_OK && !c->is_head && c->state == CONN_SEND_FILE
       && (c->out == NULL || c->out_sent >= c->out_len)) {
      /* One card read per pump call.  ws_sent re-enters conn_pump on every
         ACK - far more often than the card needs to keep TCP_SND_BUF full -
         so bounding it here does not slow the transfer.  Without it a single
         ACK cascades into a whole send buffer's worth of back-to-back reads
         (TCP_SND_BUF is 32*MSS = 46,720) and that runs inside the wifi
         drain budget, which is where that budget's overrun came from: the
         budget bounds frames handled, not the work one frame's delivery
         synchronously triggers. */
      bool did_card_read = false;

      while (1) {
         u16_t  wrote = 0u;

         if (c->dl_buf_sent >= c->dl_buf_len) {
            UINT br = 0u;
            UINT req;
            if (c->dl_remaining == 0u || c->dl_eof)
               break;
            req = (c->dl_remaining < WS_DL_READ_CHUNK)
                  ? (UINT)c->dl_remaining : (UINT)WS_DL_READ_CHUNK;
            if (c->dl_bench) {
               /* Benchmark body: zeros, full-rate.  The point is to measure
                  the network path with the SD card out of the loop entirely -
                  the file path below pays an f_read here.  Not "whatever is
                  in dl_buf": on a kept-alive connection that was the last
                  32 KB of the previous file GET. */
               memset(c->dl_buf, 0, req);
               br = req;
            } else if (did_card_read) {
               break;
            } else if (f_read(&c->dl_file, c->dl_buf, req, &br) != FR_OK
                || br == 0u) {
               /* Short of the Content-Length already promised (file truncated
                  under us via MTP or WebDAV, or a card error).  The client
                  must see a broken transfer, not a byte-accurate lie: on a
                  kept-alive socket the next response's bytes would be parsed
                  as this body's tail. */
               c->keep_alive = false;
               c->dl_eof = true;
               break;
            } else {
               did_card_read = true;
            }
            c->dl_buf_len = br;
            c->dl_buf_sent = 0u;
            c->dl_remaining -= br;
         }

         err = lwip_tcp_write_some(c->pcb, c->dl_buf + c->dl_buf_sent,
                                   c->dl_buf_len - c->dl_buf_sent, &wrote);
         if (err != ERR_OK || wrote == 0u)
            break;
         c->dl_buf_sent += wrote;
         c->bytes_queued += (uint32_t)wrote;
      }
   }

   /* framebuffer body: generate BMP rows on demand, a bounded few per
      call, so the conversion is spread across ticks rather than done in
      one long burst inside a single callback.  Skipped for HEAD - the
      caller already got the Content-Length / Content-Type headers it
      needed. */
   if (err == ERR_OK && !c->is_head && c->state == CONN_SEND_FB
       && (c->out == NULL || c->out_sent >= c->out_len)) {
      uint32_t row_padded = (c->fb_info.width * 3u + 3u) & ~3u;

      while (1) {
         u16_t  wrote = 0u;

         if (c->dl_buf_sent >= c->dl_buf_len) {
            size_t filled = 0u;

            if (c->fb_row >= c->fb_info.height)
               break;                      /* every row generated */
            /* The framebuffer is live: a mode change mid-download can
               shrink or move the allocation.  Re-check the geometry per
               refill and blank the remaining rows rather than reading
               through the stale snapshot (Content-Length has already
               been promised, so the row count cannot change). */
            if (!c->fb_stale) {
               framebuffer_export_info_t cur;
               if (!framebuffer_export_get_info(&cur)
                   || cur.address != c->fb_info.address
                   || cur.pitch != c->fb_info.pitch
                   || cur.width != c->fb_info.width
                   || cur.height != c->fb_info.height
                   || cur.bits_per_pixel != c->fb_info.bits_per_pixel
                   || cur.size < c->fb_info.size)
                  c->fb_stale = true;
            }
            /* Bound by the read chunk, not the staging buffer: dl_buf grew to
               32 KB for SD write bursts, and letting the row renderer fill all
               of it per refill quadrupled the main-loop stall on a path that
               change was not about. */
            while (c->fb_row < c->fb_info.height
                   && filled + row_padded <= WS_READ_CHUNK) {
               if (c->fb_stale)
                  memset(&c->dl_buf[filled], 0, row_padded);
               else
                  fb_render_row(&c->fb_info, c->fb_row,
                                &c->dl_buf[filled], row_padded);
               filled += row_padded;
               c->fb_row++;
            }
            if (filled == 0u)
               break;                      /* row wider than dl_buf */
            c->dl_buf_len = filled;
            c->dl_buf_sent = 0u;
         }

         err = lwip_tcp_write_some(c->pcb, c->dl_buf + c->dl_buf_sent,
                                   c->dl_buf_len - c->dl_buf_sent, &wrote);
         if (err != ERR_OK || wrote == 0u)
            break;
         c->dl_buf_sent += wrote;
         c->bytes_queued += (uint32_t)wrote;
      }
   }

   if (c->pcb != NULL)
      tcp_output(c->pcb);

   {
      bool mem_done = (c->out == NULL) || (c->out_sent >= c->out_len);
      /* For HEAD, file_done and fb_done are immediately true: the
         body branches above are skipped, so the only thing left to
         drain is the headers in c->out (covered by mem_done).
         conn_close will f_close the open dl_file on the way out. */
      bool file_done = (c->state != CONN_SEND_FILE) || c->is_head
                    || ((c->dl_buf_sent >= c->dl_buf_len)
                        && (c->dl_remaining == 0u || c->dl_eof));
      bool fb_done = (c->state != CONN_SEND_FB) || c->is_head
                    || ((c->dl_buf_sent >= c->dl_buf_len)
                        && c->fb_row >= c->fb_info.height);
      c->producing_done = mem_done && file_done && fb_done;
   }

   /* Only a connection that is actually SENDING can be completed by an
      ACK.  The interim "HTTP/1.1 100 Continue" is written straight to
      the pcb while the state is still CONN_RECV_DAV_PUT, so it is not
      accounted in c->out or c->bytes_queued.  Without this guard the
      ACK of those 25 bytes satisfies the test below - c->out is NULL
      so producing_done is true, and bytes_acked >= bytes_queued - and
      conn_reset_for_next_request would tear the upload down mid-body:
      temp file closed, .part unlinked, dav_remaining cleared, state
      back to CONN_RECV_HEADER.  The body bytes that followed were then
      parsed as a request line, which is what Windows Explorer (which
      sends Expect: 100-continue on every PUT) saw as 0x8007003A.
      Accounting the interim bytes into bytes_queued is not sufficient
      on its own, because 0 >= 0 still passes at the top of a
      body-receive state. */
   bool is_sending = (c->state == CONN_SEND_MEM)
                  || (c->state == CONN_SEND_FILE)
                  || (c->state == CONN_SEND_FB);

   if (is_sending && c->producing_done && c->bytes_acked >= c->bytes_queued) {
      if (c->keep_alive && !c->pipelined_bytes_dropped) {
         /* Response delivered and ACKed.  Reuse the TCP socket for
            the next request - this is what removes the "long pause"
            on Windows Explorer's body-bearing PUT (no fresh TCP
            handshake, no re-issue of the digest 401 challenge, and
            the unauth-PUT drain workaround does not run because the
            credentials cached on the previous request are still
            valid). */
         conn_reset_for_next_request(c);
         return false;
      }
      return conn_close(c, false);
   }

   return false;
}

/* ------------------------------------------------------------------ */
/* Response helpers                                                    */
/* ------------------------------------------------------------------ */

static bool ws_oom(ws_conn_t *c)
{
   (void)conn_close(c, true);
   return false;
}

/* True while the request being answered still has body bytes on the way
   that no handler will read: a PUT or POST answered from process_request,
   a PUT body cut short by an error, a failed upload.  Keeping such a
   connection alive would parse the rest of the body as the next request,
   so the response closes it instead (ws_connection_hdr, and
   ws_install_response for keep_alive).  A body read to its end - the
   normal PUT and upload completions, and the unauthenticated-PUT drain -
   keeps the connection. */
static bool ws_body_unread(const ws_conn_t *c)
{
   switch (c->state) {
   case CONN_RECV_HEADER:
      return c->req_body_pending;
   case CONN_RECV_DAV_PUT:
      return c->dav_put_chunked ? c->dav_chunk_state != DAV_CHUNK_TRAILER
                                : c->dav_remaining != 0u;
   case CONN_RECV_UPLOAD:
      return c->up_state != UP_EPILOGUE;
   case CONN_RECV_BBC:
      return c->bbc_have < c->bbc_need;
   default:
      return false;
   }
}

/* Install a fully built response as the connection's output and start
   sending it.  Takes ownership of r's buffer.  This is the one place the
   OOM contract is enforced: a buffer that failed to grow closes the
   connection (ws_oom) instead of being sent truncated.  Returns what the
   route should return. */
static bool ws_install_response(ws_conn_t *c, ws_strbuf_t *r, conn_state_t state)
{
   if (r->failed) {
      sb_free(r);
      return ws_oom(c);
   }
   free(c->out);
   c->out = r->data;
   c->out_len = r->len;
   c->out_sent = 0u;
   c->bytes_queued = 0u;
   c->bytes_acked = 0u;
   if (ws_body_unread(c))
      c->keep_alive = false;
   c->state = state;
   conn_pump(c);
   return true;
}

/* RFC 9110 10.1.1: a request that arrived with "Expect: 100-continue" gets
   the interim 100 before its body is read.  Windows Explorer's
   MiniRedirector sends it on every PUT and waits for it. */
static void ws_send_100_continue_if_expected(ws_conn_t *c)
{
   char expect_hdr[32];
   if (ws_find_header(c->reqhdr, c->reqhdr_len, "Expect",
                      expect_hdr, sizeof expect_hdr)
       && ws_strcasestr(expect_hdr, "100-continue") != NULL
       && c->pcb != NULL) {
      static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
      (void)tcp_write(c->pcb, cont, (u16_t)(sizeof cont - 1u),
                      TCP_WRITE_FLAG_COPY);
      (void)tcp_output(c->pcb);
   }
}

/* Returns the Connection: header line every response should include.
   When this connection has been kept alive for the next request the
   client gets "Connection: keep-alive\r\n"; otherwise "close\r\n" so
   the client tears the socket down after the response.  Including
   the header explicitly on every response is required by RFC 9112
   §9.1 / §9.6 for the "close" case and recommended for "keep-alive"
   so the intent is unambiguous to HTTP/1.0 clients. */
static const char *ws_connection_hdr(const ws_conn_t *c)
{
   return (c->keep_alive && !ws_body_unread(c)) ? "Connection: keep-alive\r\n"
                                                : "Connection: close\r\n";
}

/* Reset all per-request state on a kept-alive connection so the
   next request starts from a known empty position.  Everything
   conn_close releases is released here too (conn_release_resources),
   but the TCP pcb is preserved. */
static void conn_reset_for_next_request(ws_conn_t *c)
{
   if (c == NULL)
      return;
   conn_release_resources(c);
   c->copy_dst_existed = false;
   c->bytes_queued = 0u;
   c->bytes_acked = 0u;
   c->producing_done = false;
   c->poll_count = 0u;
   c->is_head = false;
   c->dav_put_draining = false;
   c->dav_put_chunked = false;
   c->dav_put_in_place = false;
   c->dav_put_buf_len = 0u;
   c->dav_remaining = 0u;
   c->dav_put_target[0] = '\0';
   c->dav_put_tmppath[0] = '\0';
   c->dl_remaining = 0u;
   c->dl_eof = false;
   c->dl_bench = false;
   c->dl_buf_len = 0u;
   c->dl_buf_sent = 0u;
   c->up_state = UP_PART_HEADER;
   c->up_complete = false;
   c->up_head_len = 0u;
   c->up_tail_len = 0u;
   c->up_delim_len = 0u;
   c->up_bytes_written = 0u;
   c->fb_row = 0u;
   c->fb_stale = false;
   c->pipelined_bytes_dropped = false;
   c->req_body_pending = false;
   c->reqhdr_len = 0u;
   c->reqhdr[0] = '\0';
   c->state = CONN_RECV_HEADER;
}

/* Wrap an HTML body strbuf in a complete HTTP response and start it.
   Always consumes `body`.  Returns false only if the connection had to
   be aborted (out of memory). */
/* As ws_finish_html but text/plain, for machine-read diagnostics. */
static bool ws_finish_typed(ws_conn_t *c, int status, const char *stext,
                            const char *ctype, ws_strbuf_t *body)
{
   ws_strbuf_t r;

   if (body->failed) {
      sb_free(body);
      return ws_oom(c);
   }

   sb_init(&r);
   sb_printf(&r,
             "HTTP/1.1 %d %s\r\n"
             "Content-Type: %s\r\n"
             "Content-Length: %lu\r\n"
             "%s"
             "\r\n",
             status, stext, ctype, (unsigned long)body->len,
             ws_connection_hdr(c));
   if (body->len > 0u && body->data != NULL)
      sb_write(&r, body->data, body->len);
   sb_free(body);

   return ws_install_response(c, &r, CONN_SEND_MEM);
}

/* text/plain and text/html bodies differ only in the Content-Type. */
static bool ws_finish_text(ws_conn_t *c, int status, const char *stext,
                           ws_strbuf_t *body)
{
   return ws_finish_typed(c, status, stext, "text/plain; charset=utf-8", body);
}

static bool ws_finish_html(ws_conn_t *c, int status, const char *stext,
                           ws_strbuf_t *body)
{
   return ws_finish_typed(c, status, stext, "text/html; charset=utf-8", body);
}


/* Build a 401 Unauthorized response carrying the digest challenge.
   Used both on the very first request (no Authorization header) and on
   stale=true. */
static bool ws_send_auth_challenge(ws_conn_t *c, bool stale)
{
   char         challenge[WS_AUTH_HEADER_MAX];
   size_t       challenge_len = ws_digest_build_challenge(challenge,
                                                          sizeof challenge,
                                                          stale);
   ws_strbuf_t  r;
   static const char body[] =
      "<!DOCTYPE html><html><body><h1>401 Unauthorized</h1>"
      "<p>This resource requires authentication.</p></body></html>";

   if (challenge_len == 0u)
      return ws_oom(c);

   sb_init(&r);
   sb_printf(&r,
             "HTTP/1.1 401 Unauthorized\r\n"
             "%s"
             "Content-Type: text/html; charset=utf-8\r\n"
             "Content-Length: %u\r\n"
             "%s"
             "\r\n",
             challenge, (unsigned int)(sizeof(body) - 1u),
             ws_connection_hdr(c));
   sb_write(&r, body, sizeof(body) - 1u);

   return ws_install_response(c, &r, CONN_SEND_MEM);
}

static bool ws_error(ws_conn_t *c, int status, const char *stext,
                     const char *msg)
{
   ws_strbuf_t b;
   /* Log error responses to the debug console, but skip the 404
      misses that Windows Explorer generates on every directory open
      (desktop.ini, Thumbs.db, "AlbumArtSmall.jpg", "Folder.jpg" and
      similar probes - they're entirely routine and would otherwise
      drown the rest of the trace). */
   if (wifi_debug_enabled() && status != 404)
      wifi_debug_printf("RESP %d %s : %s\n", status, stext, msg);
   sb_init(&b);
   page_open(&b, stext);
   sb_printf(&b, "<h1>%d ", status);
   sb_html(&b, stext);
   sb_puts(&b, "</h1><div class=\"card\"><p class=\"err\">");
   sb_html(&b, msg);
   sb_puts(&b, "</p><p><a href=\"/\">Return home</a></p></div>");
   page_close(&b);
   return ws_finish_html(c, status, stext, &b);
}

/* 405 Method Not Allowed with the RFC 9110 §10.2.1-required Allow
   header.  Without Allow, generic HTTP clients (curl, browsers,
   strict WebDAV stacks) cannot tell which methods would succeed
   instead, and some hold the connection trying to puzzle out
   alternatives.  The default Allow list ("OPTIONS, GET, HEAD,
   PROPFIND") covers the routes accessible at every URL; callers
   that have a tighter set (e.g. "OPTIONS, PROPFIND" on the root
   for PUT-rejected paths) pass it through `allow_methods`. */
static bool ws_method_not_allowed(ws_conn_t *c,
                                  const char *allow_methods,
                                  const char *msg)
{
   ws_strbuf_t b;
   ws_strbuf_t r;
   if (wifi_debug_enabled())
      wifi_debug_printf("RESP 405 Method Not Allowed : %s\n", msg);
   sb_init(&b);
   page_open(&b, "Method Not Allowed");
   sb_puts(&b, "<h1>405 Method Not Allowed</h1>"
               "<div class=\"card\"><p class=\"err\">");
   sb_html(&b, msg);
   sb_puts(&b, "</p><p><a href=\"/\">Return home</a></p></div>");
   page_close(&b);
   if (b.failed) { sb_free(&b); return ws_oom(c); }
   sb_init(&r);
   sb_printf(&r,
             "HTTP/1.1 405 Method Not Allowed\r\n"
             "Allow: %s\r\n"
             "Content-Type: text/html; charset=utf-8\r\n"
             "Content-Length: %lu\r\n"
             "%s"
             "\r\n",
             allow_methods, (unsigned long)b.len,
             ws_connection_hdr(c));
   sb_write(&r, b.data, b.len);
   sb_free(&b);
   return ws_install_response(c, &r, CONN_SEND_MEM);
}

/* ------------------------------------------------------------------ */
/* Page routes                                                         */
/* ------------------------------------------------------------------ */

static bool route_home(ws_conn_t *c)
{
   ws_strbuf_t b;
   sb_init(&b);
   page_open(&b, "Pi1MHz");
   sb_puts(&b,
      "<h1>Pi1MHz Web Interface</h1>"
      "<div class=\"card\">"
      "<p>Transfer files to and from the SD card, view the Pi VDU "
      "screen, or check the network status.</p>"
      "<p><a href=\"/files/\">Browse SD card files &rarr;</a></p>"
      "<p><a href=\"/framebuffer\">View the framebuffer &rarr;</a></p>"
      "<p><a href=\"/status\">Network status &rarr;</a></p>"
      "<p><a href=\"/aun\">AUN status &rarr;</a></p>"
      "<p><a href=\"/reboot\">Reboot the Pi &rarr;</a></p>"
      "<p><a href=\"/probe\">Probe: remote debug and control &rarr;</a></p>"
      "</div>");
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

static bool route_aun(ws_conn_t *c)
{
   /* aun_status_text() formats the AUN engine state (station, map,
      queue depth, counters) as plain text; present it preformatted. */
   ws_strbuf_t b;
   char *eco = malloc(1536);
   if (eco == NULL)
      return ws_oom(c);

   aun_status_text(eco, 1536u);
   sb_init(&b);
   page_open(&b, "AUN");
   sb_puts(&b, "<h1>AUN</h1><div class=\"card\"><pre>");
   sb_html(&b, eco);
   sb_puts(&b, "</pre></div>");
   free(eco);
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

/* GET /fcodes - the recent F-code exchanges as plain text, oldest first.
   Deliberately its own route rather than a /status row: those share one
   144-byte buffer and a long list would be truncated without saying so. */
static bool route_fcodes(ws_conn_t *c)
{
   ws_strbuf_t b;
   char *text = malloc(24576);
   if (text == NULL)
      return ws_oom(c);
   text[0] = '\0';
   (void)fcodeHistoryText(text, 24576u);
   sb_init(&b);
   sb_puts(&b, text);
   free(text);
   return ws_finish_text(c, 200, "OK", &b);
}

/* GET /vdulog - the VDU commands the drain consumed (vdu_log=1), oldest
   first, as text.  Its own route for the same reason as /fcodes. */
static bool route_vdulog(ws_conn_t *c)
{
   ws_strbuf_t b;
   char *text = malloc(65536);
   if (text == NULL)
      return ws_oom(c);
   text[0] = '\0';
   (void)fb_vdu_log_text(text, 65536u);
   sb_init(&b);
   sb_puts(&b, text);
   free(text);
   return ws_finish_text(c, 200, "OK", &b);
}

/* GET /edid - the screen's EDID as read at boot, hex, 16 bytes a line,
   with the Display mode verdict first.  For "what does this screen claim"
   questions: the panel's size and shape, its preferred timing, its refresh
   range and the CEA modes it lists are all in there. */
static bool route_edid(ws_conn_t *c)
{
   ws_strbuf_t b;
   const uint8_t *e;
   unsigned n = display_mode_edid(&e);
   sb_init(&b);
   sb_printf(&b, "Display mode: %s\n", display_mode_report());
   if (n == 0u)
      sb_puts(&b, "no EDID read\n");
   for (unsigned i = 0; i < n; i++)
      sb_printf(&b, "%02x%c", e[i], ((i & 15u) == 15u) ? '\n' : ' ');
   return ws_finish_text(c, 200, "OK", &b);
}

/* /status, one function per section.  Each section writes its rows in the
   order they always had; route_status runs them through status_sections[].
   The values read once per view and shared by several sections ride in
   status_ctx_t, read in the order route_status always read them. */
typedef struct {
   const wifi_config_t       *cfg;
   const wifi_lwip_context_t *lw;
   sdio_runtime_status_t      rs;
} status_ctx_t;

/* Firmware version and config file. */
static void status_firmware(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   table_row(b, "Firmware", helpers_firmware_version());
   {
      int keys;
      if (config_file_found(&keys)) {
         snprintf(tmp, sizeof tmp, "Pi1MHz.cfg: %d keys", keys);
         table_row(b, "Config", tmp);
      } else {
         table_row(b, "Config", "Pi1MHz.cfg not found: defaults in use");
      }
   }
}

/* WiFi association: SSID, hostname, signal, link rate. */
static void status_wifi_link(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   if (wifi_link_is_wired()) {
      usb_ether_counts_t n;
      usb_ether_counts(&n);
      snprintf(tmp, sizeof tmp, "Ethernet (LAN7515), link %s",
               usb_ether_link_up() ? "up" : "down");
      table_row(b, "Network link", tmp);
      snprintf(tmp, sizeof tmp, "%lu sent, %lu received, %lu dropped, %lu errors",
               (unsigned long)n.tx_frames, (unsigned long)n.rx_frames,
               (unsigned long)n.tx_dropped, (unsigned long)(n.rx_errors + n.usb_errors));
      table_row(b, "Ethernet frames", tmp);
      if (usb_ether_error()[0] != '\0')
         table_row(b, "Ethernet error", usb_ether_error());
      table_row(b, "Hostname",
                (ctx->cfg != NULL && ctx->cfg->hostname[0] != '\0')
                   ? ctx->cfg->hostname : "(default)");
      return;
   }
   if (board_wired_ethernet() && usb_ether_error()[0] != '\0')
      table_row(b, "Ethernet", usb_ether_error());

   table_row(b, "SSID",
             (ctx->cfg != NULL && ctx->cfg->ssid[0] != '\0') ? ctx->cfg->ssid : "(not set)");
   table_row(b, "Hostname",
             (ctx->cfg != NULL && ctx->cfg->hostname[0] != '\0')
                ? ctx->cfg->hostname : "(default)");

   /* Signal strength.  Only read RSSI when this page is viewed: the
      request is flagged here and the actual ioctl runs off the TCP
      callback in webserver_poll -> sdio_runtime_rssi_poll.  So the first
      view shows "(querying)" and the value appears on the next refresh,
      the same deferred-cache pattern as SD free space below. */
   if (sdio_runtime_link_is_up()) {
      int32_t rssi;
      sdio_runtime_request_rssi();
      /* Requested per view rather than on a timer.  A timer meant a control
         ioctl every couple of seconds forever, and control frames bypass the
         SDPCM credit window - continuous uninvited traffic into the chip is
         not something a diagnostic should introduce.  The cost is that the
         figure shown is the one fetched for the previous view: refresh twice
         when taking a reading, and never treat two consecutive views as a
         delta over the interval between them. */
      sdio_runtime_request_pktcnts();
      sdio_runtime_request_rate();
      sdio_runtime_request_ap();
      if (sdio_runtime_get_rssi(&rssi)) {
         snprintf(tmp, sizeof tmp, "%ld dBm", (long)rssi);
         table_row(b, "Signal (RSSI)", tmp);
      } else {
         table_row(b, "Signal (RSSI)", "(querying)");
      }
      {
         int32_t rate;
         if (sdio_runtime_get_rate(&rate) && rate > 0) {
            snprintf(tmp, sizeof tmp, "%ld.%ld Mbit/s",
                     (long)(rate / 2), (long)((rate & 1) * 5));
            table_row(b, "Link rate (TX)", tmp);
         } else {
            table_row(b, "Link rate (TX)", "(querying)");
         }
      }
      {
         uint8_t bssid[6];
         uint8_t channel;
         if (sdio_runtime_get_ap_bssid(bssid)) {
            snprintf(tmp, sizeof tmp, "%02x:%02x:%02x:%02x:%02x:%02x",
                     bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
            table_row(b, "Access point (BSSID)", tmp);
         } else {
            table_row(b, "Access point (BSSID)", "(querying)");
         }
         if (sdio_runtime_get_ap_channel(&channel)) {
            snprintf(tmp, sizeof tmp, "%u", (unsigned)channel);
            table_row(b, "Channel", tmp);
         } else {
            table_row(b, "Channel", "(querying)");
         }
      }
   }
}

/* IP configuration, time service, chip MAC. */
static void status_network(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];
   uint8_t mac[6];

   if (ctx->lw != NULL) {
      char ip[20];
      ws_ip_str(netif_ip4_addr(&ctx->lw->netif), ip, sizeof ip);
      table_row(b, "IP address", ip);
      ws_ip_str(netif_ip4_netmask(&ctx->lw->netif), ip, sizeof ip);
      table_row(b, "Netmask", ip);
      ws_ip_str(netif_ip4_gw(&ctx->lw->netif), ip, sizeof ip);
      table_row(b, "Gateway", ip);
      wifi_service_ntp_server_text(tmp, sizeof tmp);
      table_row(b, "NTP server", tmp);
      wifi_service_time_zone_text(tmp, sizeof tmp);
      table_row(b, "Time zone", tmp);
      wifi_service_time_offset_text(tmp, sizeof tmp);
      table_row(b, "Time shift", tmp);
   }

   /* Show the chip's actual transmit MAC (captured at boot via the
      cur_etheraddr GET-VAR), not the VC4 mailbox value - they are
      DIFFERENT addresses when NVRAM patching is off.  The chip MAC
      is what the AP sees, and it is what lwIP advertises, so it is
      the only one worth showing on /status. */
   if (wifi_link_is_wired() ? usb_ether_mac(mac) : sdio_runtime_get_chip_mac(mac)) {
      snprintf(tmp, sizeof tmp, "%02X:%02X:%02X:%02X:%02X:%02X",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
      table_row(b, "MAC address", tmp);
   }
}

/* Frame counters, RX gate, TX path. */
static void status_wifi_counters(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   snprintf(tmp, sizeof tmp, "%lu", (unsigned long)ctx->rs.tx_frames);
   table_row(b, "Frames sent", tmp);
   snprintf(tmp, sizeof tmp, "%lu", (unsigned long)ctx->rs.rx_frames);
   table_row(b, "Frames received", tmp);
   if (ctx->rs.tx_resyncs != 0u) {
      snprintf(tmp, sizeof tmp, "%lu", (unsigned long)ctx->rs.tx_resyncs);
      table_row(b, "Transmit resyncs", tmp);
   }
   if (ctx->rs.rejoins != 0u) {
      snprintf(tmp, sizeof tmp, "%lu", (unsigned long)ctx->rs.rejoins);
      table_row(b, "Rejoins", tmp);
   }
   if (wifi_lwip_rx_pbuf_drops() != 0u) {
      snprintf(tmp, sizeof tmp, "%lu", (unsigned long)wifi_lwip_rx_pbuf_drops());
      table_row(b, "Frames dropped (no pbuf)", tmp);
   }
   {
      uint32_t sk = 0u, sw = 0u, ms = 0u, hi = 0u;
      bool armed = false;
      sdio_runtime_rx_gate_counts(&sk, &sw, &ms, &armed, &hi);
      /* The counts exist only with wifi_diag=1; a "0 MISSED" from a build
         that is not counting would read as a clean bill of health. */
      if (sdio_runtime_diag_enabled())
         snprintf(tmp, sizeof tmp,
                  "%s %lu high / %lu skipped / %lu sweeps / %lu MISSED",
                  armed ? "armed:" : "OFF:", (unsigned long)hi,
                  (unsigned long)sk, (unsigned long)sw, (unsigned long)ms);
      else
         snprintf(tmp, sizeof tmp, "%s (counts: wifi_diag=1)", armed ? "armed" : "OFF");
      table_row(b, "RX interrupt gate", tmp);
   }
   {
      uint32_t q = 0u, stale_n = 0u, df = 0u, hm = 0u;
      wifi_lwip_tx_path_counts(&q, &stale_n, &df, &hm);
      /* queued/stale/fail are real counters; only the wait maximum is a
         wifi_diag=1 measurement. */
      int o = snprintf(tmp, sizeof tmp, "%lu queued / %lu stale / %lu fail",
                       (unsigned long)q, (unsigned long)stale_n, (unsigned long)df);
      if (sdio_runtime_diag_enabled() && o > 0 && (size_t)o < sizeof tmp)
         snprintf(tmp + o, sizeof tmp - (size_t)o, " / %lu us max wait", (unsigned long)hm);
      table_row(b, "TX path", tmp);
   }
}

/* TX glom and per-pass feed diagnostics. */
static void status_txglom(ws_strbuf_t *b, const status_ctx_t *ctx)
{
#if WIFI_LWIP_RX_PROFILE
   char tmp[256];   /* the RX cost/frame row is its only user */
#endif

   {
      /* TX glom row: shown when wifi_txglom is configured, or when the
         channel-3 tripwire has ever fired (which must be visible even on
         a build where glom was later turned off). */
      uint8_t  glom_cfg = 0u;
      bool     glom_active = false;
      uint32_t g_supers = 0u, g_subs = 0u, g_falls = 0u, g_ch3 = 0u;

      sdio_runtime_txglom_status(&glom_cfg, &glom_active,
                                 &g_supers, &g_subs, &g_falls, &g_ch3);
      if (glom_cfg != 0u || g_ch3 != 0u) {
         char big[128];
         int o = snprintf(big, sizeof big, "%s limit %u - ",
                          glom_active ? "active," : "OFF (not negotiated),",
                          (unsigned)glom_cfg);

         /* supers/subs count only with wifi_diag=1; fallbacks and ch3 are
            always counted (fallbacks drives a decision in sdio.c). */
         if (sdio_runtime_diag_enabled() && o > 0 && (size_t)o < sizeof big)
            o += snprintf(big + o, sizeof big - (size_t)o, "supers %lu / subs %lu / ",
                          (unsigned long)g_supers, (unsigned long)g_subs);
         if (o > 0 && (size_t)o < sizeof big)
            snprintf(big + o, sizeof big - (size_t)o, "fallbacks %lu / ch3 %lu%s",
                     (unsigned long)g_falls, (unsigned long)g_ch3,
                     (g_ch3 != 0u) ? " TRIPWIRE!" : "");
         table_row(b, "TX glom", big);
      }
   }
   {
      /* Glom feed diagnostics (wifi_diag=1): which batch sizes actually
         went out, and frames carried per credit refill - the number that
         governs throughput once CMD53 count stops mattering. */
      uint32_t bh[5];
      uint32_t refills = 0u;

      if (sdio_runtime_txglom_diag(bh, &refills)) {
         char   big[160];
         size_t off;

         off = (size_t)snprintf(big, sizeof big,
                  "1:%lu 2-3:%lu 4-7:%lu 8-15:%lu 16+:%lu",
                  (unsigned long)bh[0], (unsigned long)bh[1],
                  (unsigned long)bh[2], (unsigned long)bh[3],
                  (unsigned long)bh[4]);
         if (refills != 0u && off < sizeof big)
            snprintf(big + off, sizeof big - off,
                     " - %lu refills, %lu.%02lu frames/refill",
                     (unsigned long)refills,
                     (unsigned long)(ctx->rs.tx_frames / refills),
                     (unsigned long)(((uint64_t)ctx->rs.tx_frames * 100u
                                      / refills) % 100u));
         table_row(b, "TX glom batches", big);
      }
   }
   {
      /* Per-pass feed histograms (wifi_diag=1): how many frames each
         producer hands the TX path per service pass, and how many RX
         frames a pass drains - the numbers that say why glom batches
         are the size they are. */
      uint32_t th[6], blh[6], oh[6], rxh[6];

      if (wifi_lwip_pass_diag_read(th, blh, oh, rxh)) {
         char big[192];

         snprintf(big, sizeof big,
                  "0:%lu 1:%lu 2-3:%lu 4-7:%lu 8-15:%lu 16+:%lu",
                  (unsigned long)th[0], (unsigned long)th[1],
                  (unsigned long)th[2], (unsigned long)th[3],
                  (unsigned long)th[4], (unsigned long)th[5]);
         table_row(b, "TX feed/pass (TCP)", big);
#ifdef DEBUG                        /* the rig exists in DEBUG builds only */
         snprintf(big, sizeof big,
                  "0:%lu 1:%lu 2-3:%lu 4-7:%lu 8-15:%lu 16+:%lu",
                  (unsigned long)blh[0], (unsigned long)blh[1],
                  (unsigned long)blh[2], (unsigned long)blh[3],
                  (unsigned long)blh[4], (unsigned long)blh[5]);
         table_row(b, "TX feed/pass (udpblast)", big);
#endif
         snprintf(big, sizeof big,
                  "0:%lu 1:%lu 2-3:%lu 4-7:%lu 8-15:%lu 16+:%lu",
                  (unsigned long)oh[0], (unsigned long)oh[1],
                  (unsigned long)oh[2], (unsigned long)oh[3],
                  (unsigned long)oh[4], (unsigned long)oh[5]);
         table_row(b, "TX feed/pass (other)", big);
         snprintf(big, sizeof big,
                  "1:%lu 2-3:%lu 4-7:%lu 8-15:%lu 16+:%lu",
                  (unsigned long)rxh[1], (unsigned long)rxh[2],
                  (unsigned long)rxh[3], (unsigned long)rxh[4],
                  (unsigned long)rxh[5]);
         table_row(b, "RX drained/pass", big);
      }
   }
#if WIFI_LWIP_RX_PROFILE
   {
      uint32_t sdio_avg = 0u, lwip_avg = 0u, prof_frames = 0u;

      wifi_lwip_rx_profile_read(&sdio_avg, &lwip_avg, &prof_frames);
      snprintf(tmp, sizeof tmp, "sdio %lu / lwip %lu cycles avg over %lu",
               (unsigned long)sdio_avg, (unsigned long)lwip_avg,
               (unsigned long)prof_frames);
      table_row(b, "RX cost/frame", tmp);
   }
#endif
}

/* SDIO credit, grant, fn2 bus and mailbox diagnostics. */
static void status_sdio_diag(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   {
      /* Credit-window instrumentation rows: only when wifi_diag=1 (the
         getter refuses while disabled, so a release /status is unchanged). */
      uint32_t dh[7];
      uint32_t rh[6];
      uint8_t  dmin = 0u, dmax = 0u;
      uint32_t rmax = 0u;

      if (sdio_runtime_credit_diag(dh, &dmin, &dmax, rh, &rmax)) {
         char big[160];

         snprintf(big, sizeof big,
                  "0:%lu 1:%lu 2:%lu 3:%lu 4-7:%lu 8-15:%lu 16+:%lu min:%u max:%u",
                  (unsigned long)dh[0], (unsigned long)dh[1],
                  (unsigned long)dh[2], (unsigned long)dh[3],
                  (unsigned long)dh[4], (unsigned long)dh[5],
                  (unsigned long)dh[6], (unsigned)dmin, (unsigned)dmax);
         table_row(b, "Credit depth (RX refresh)", big);
         snprintf(big, sizeof big,
                  "<100us:%lu <500us:%lu <1ms:%lu <5ms:%lu "
                  "<20ms:%lu 20ms+:%lu max:%lu us",
                  (unsigned long)rh[0], (unsigned long)rh[1],
                  (unsigned long)rh[2], (unsigned long)rh[3],
                  (unsigned long)rh[4], (unsigned long)rh[5],
                  (unsigned long)rmax);
         table_row(b, "Credit reopen latency", big);
      }
   }
   {
      /* Grant-loop latency (wifi_diag=1): how quickly the host collects
         an asserted DAT1, against how often the dongle grants credits.
         Latency a visible fraction of the interval = host is late;
         otherwise the dongle's own cadence governs. */
      uint32_t gh[6], gp[6];

      if (sdio_runtime_grant_diag(gh, gp)) {
         char big[160];

         snprintf(big, sizeof big,
                  "<50us:%lu <100us:%lu <250us:%lu <1ms:%lu <5ms:%lu 5ms+:%lu",
                  (unsigned long)gh[0], (unsigned long)gh[1],
                  (unsigned long)gh[2], (unsigned long)gh[3],
                  (unsigned long)gh[4], (unsigned long)gh[5]);
         table_row(b, "RX gate service latency", big);
         snprintf(big, sizeof big,
                  "<500us:%lu <1ms:%lu <2ms:%lu <5ms:%lu <10ms:%lu 10ms+:%lu",
                  (unsigned long)gp[0], (unsigned long)gp[1],
                  (unsigned long)gp[2], (unsigned long)gp[3],
                  (unsigned long)gp[4], (unsigned long)gp[5]);
         table_row(b, "Grant interval", big);
      }
   }
   {
      uint32_t dpf = sdio_runtime_tx_data_phase_fails();

      if (dpf != 0u) {
         snprintf(tmp, sizeof tmp, "%lu", (unsigned long)dpf);
         table_row(b, "TX data-phase fails", tmp);
      }
   }
#ifdef DEBUG
   {
      uint32_t bl_sent = 0u, bl_rem = 0u, bl_us = 0u;

      wifi_lwip_udpblast_stats(&bl_sent, &bl_rem, &bl_us);
      if (bl_sent != 0u || bl_rem != 0u) {
         snprintf(tmp, sizeof tmp, "%lu sent / %lu left / %lu.%03lu s",
                  (unsigned long)bl_sent, (unsigned long)bl_rem,
                  (unsigned long)(bl_us / 1000000u),
                  (unsigned long)((bl_us / 1000u) % 1000u));
         table_row(b, "UDP blast", tmp);
      }
   }
#endif
   {
      int32_t pm = -1;
      if (sdio_runtime_get_powersave_mode(&pm)) {
         snprintf(tmp, sizeof tmp, "%ld%s", (long)pm,
                  (pm == 0) ? " (off, as requested)" : " (ON - AP will buffer!)");
         table_row(b, "Power save (WLC_GET_PM)", tmp);
      }
   }
   {
      uint32_t fb_us = 0u, fb_bytes = 0u, fb_ops = 0u;
      static uint32_t fn2_last_read_us;

      if (sdio_runtime_fn2_diag(&fb_us, &fb_bytes, &fb_ops)) {
         uint32_t now_us  = RPI_GetSystemTime();
         uint32_t span_us = now_us - fn2_last_read_us;

         fn2_last_read_us = now_us;
         if (span_us != 0u) {
            snprintf(tmp, sizeof tmp,
                     "%lu%% busy (%lu us of %lu ms), %lu ops, %lu KB",
                     (unsigned long)((uint64_t)fb_us * 100u / span_us),
                     (unsigned long)fb_us, (unsigned long)(span_us / 1000u),
                     (unsigned long)fb_ops, (unsigned long)(fb_bytes / 1024u));
            table_row(b, "fn2 data bus", tmp);
         }
      }
   }
   {
      uint32_t sh[6];

      if (sdio_runtime_credit_spend_diag(sh)) {
         snprintf(tmp, sizeof tmp,
                  "<50us:%lu <100us:%lu <250us:%lu <1ms:%lu <5ms:%lu 5ms+:%lu",
                  (unsigned long)sh[0], (unsigned long)sh[1],
                  (unsigned long)sh[2], (unsigned long)sh[3],
                  (unsigned long)sh[4], (unsigned long)sh[5]);
         table_row(b, "Credit grant -> spend", tmp);
      }
   }
   {
      uint32_t mb_ints = 0u, mb_or = 0u, mb_last = 0u, mb_fc = 0u;
      uint32_t mb_services = 0u, mb_int_or = 0u;

      if (sdio_runtime_mailbox_diag(&mb_ints, &mb_or, &mb_last, &mb_fc,
                                    &mb_services, &mb_int_or)) {
         snprintf(tmp, sizeof tmp,
                  "%lu reads (int bits 0x%08lx) / %lu ints / hmb 0x%08lx last 0x%08lx / %lu fc",
                  (unsigned long)mb_services, (unsigned long)mb_int_or,
                  (unsigned long)mb_ints, (unsigned long)mb_or,
                  (unsigned long)mb_last, (unsigned long)mb_fc);
         table_row(b, "Mailbox (HMB_DATA)", tmp);
      }
   }
}

/* 802.11n/AMPDU, test iovar, delta stats, link-loss detect. */
static void status_chip_iovars(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   {
      int32_t  fw_wsize = -1, fw_ampdu = -1, fw_nmode = -1;
      uint32_t set_wsize = 0u;

      if (sdio_runtime_get_ampdu_defaults(&fw_wsize, &set_wsize,
                                          &fw_ampdu, &fw_nmode)) {
         char ws[12], amp[12], nm[12];

         ws_iovar_text(ws, sizeof ws, fw_wsize);
         ws_iovar_text(amp, sizeof amp, fw_ampdu);
         ws_iovar_text(nm, sizeof nm, fw_nmode);
         snprintf(tmp, sizeof tmp, "ampdu %s, nmode %s", amp, nm);
         table_row(b, "802.11n state", tmp);
         if (set_wsize != 0u)
            snprintf(tmp, sizeof tmp,
                     "firmware ba_wsize %s, join sets %lu",
                     ws, (unsigned long)set_wsize);
         else
            snprintf(tmp, sizeof tmp,
                     "firmware ba_wsize %s, join sets none (wifi_ampdu=0)", ws);
         table_row(b, "AMPDU limits", tmp);
      }
      {  /* wifi_test_iovars slot 0, read back out of the chip: the only
            proof a SET landed rather than being silently ignored. */
         const char *iv_name = NULL;
         int32_t     iv_val  = 0;
         if (sdio_runtime_get_test_iovar_readback(&iv_name, &iv_val)) {
            if (iv_val == -1)
               snprintf(tmp, sizeof tmp, "%s: no answer", iv_name);
            else if (iv_val == -2)
               snprintf(tmp, sizeof tmp, "%s: REFUSED by firmware", iv_name);
            else
               snprintf(tmp, sizeof tmp, "%s reads back %ld", iv_name, (long)iv_val);
            table_row(b, "Test iovar", tmp);
         }
      }
      {  /* delta_stats, sampled on demand: separates "the medium is busy"
            (rxcrsglitch climbing) from "we are retransmitting" (txretrans /
            txfail climbing).  Only sampled when wifi_test_iovars armed
            delta_stats_interval, so a normal build never issues the ioctl. */
         const char *iv_name = NULL;
         int32_t     iv_val  = 0;
         if (sdio_runtime_get_test_iovar_readback(&iv_name, &iv_val)
             && iv_name != NULL && strstr(iv_name, "delta_stats") != NULL) {
            uint32_t txf = 0, txr = 0, txfail = 0, glitch = 0;
            if (sdio_runtime_sample_delta_stats(&txf, &txr, &txfail, &glitch))
               snprintf(tmp, sizeof tmp,
                        "txframe %lu retrans %lu fail %lu rxcrsglitch %lu",
                        (unsigned long)txf, (unsigned long)txr,
                        (unsigned long)txfail, (unsigned long)glitch);
            else
               snprintf(tmp, sizeof tmp, "no answer (interval armed?)");
            table_row(b, "Delta stats", tmp);
         }
      }
   }
   table_row(b, "Link-loss detect", ctx->rs.link_flag_trusted ? "armed" : "not armed");
}

/* H264 decoder, planes, display mode, video player, F-code. */
static void status_video(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   if (h264dec_running()) {
      bool     out_en = false, reconf = false;
      uint32_t nreg = 0, narm = 0;
      h264dec_output_state(&out_en, &reconf, &nreg, &narm);
      uint32_t in_free = 0; bool eos = false;
      h264dec_input_state(&in_free, &eos);
      /* out/reg/armed is the handshake that strands the decoder after a
         BREAK: "feeds N back 0" with armed 0 says nothing is waiting for a
         picture, and out=0 says the port never came back up. */
      snprintf(tmp, sizeof tmp,
               "running, %lu frames decoded, out %s%s reg %lu armed %lu, in free %lu/%u%s",
               (unsigned long)h264dec_frames_decoded(),
               out_en ? "on" : "OFF", reconf ? " reconf-pending" : "",
               (unsigned long)nreg, (unsigned long)narm,
               (unsigned long)in_free, (unsigned)H264DEC_INPUT_BUFFERS,
               eos ? " eos-owed" : "");
      table_row(b, "H264 decoder", tmp);
   }
   /* Always shown: with the decoder not running these are the only view of
      why a lazy bring-up refused (and of the last F-code the Beeb sent). */
   {
      /* HVS plane geometry - ground truth for the overlay rectangles.
         Its own buffer: seven planes plus the display line need ~250
         chars, and sharing the 144-byte tmp silently truncated the row
         after four planes - which reads as "the VP5 side strips were
         never created" and cost an evening chasing a reporting artefact. */
      char planes[288];
      size_t o = 0;
      uint32_t dw = 0, dh = 0;
      for (uint32_t pl = 0; pl < 7u && o < sizeof planes - 40; pl++) {
         uint32_t x, y, w, h, sw, sh;
         screen_geometry_report(pl, &dw, &dh, &x, &y, &w, &h, &sw, &sh);
         if (!w && !h)
            continue;
         bool wanted = false, gated = false;
         bool shown = screen_plane_shown(pl, &wanted, &gated);
         o += (size_t)snprintf(planes + o, sizeof planes - o, "%lu:%lux%lu@%lu,%lu src %lux%lu%s  ",
                               (unsigned long)pl, (unsigned long)w, (unsigned long)h,
                               (unsigned long)x, (unsigned long)y,
                               (unsigned long)sw, (unsigned long)sh,
                               shown ? "" : (gated ? " HIDDEN(gated)" : wanted ? " HIDDEN(wanted)" : " HIDDEN(off)"));
         /* snprintf returns what it WOULD have written, so o can run past
            the buffer and make the next "sizeof - o" underflow */
         if (o >= sizeof planes) o = sizeof planes - 1u;
      }
      {
         uint32_t mhz = screen_refresh_mhz();
         o += (size_t)snprintf(planes + o, sizeof planes - o, "display %lux%lu",
                               (unsigned long)dw, (unsigned long)dh);
         if (o >= sizeof planes) o = sizeof planes - 1u;
         if (mhz)
            snprintf(planes + o, sizeof planes - o, " @ %lu.%02lu Hz",
                     (unsigned long)(mhz / 1000u), (unsigned long)((mhz % 1000u) / 10u));
      }
      table_row(b, "Planes", planes);
      table_row(b, "Display mode", display_mode_report());

      /* VP5 strips: the rectangle they were built around, against plane 1's
         live geometry above - a disagreement means a MODE change moved the
         computer plane and the reframe hook did not follow it. */
      uint32_t g[6];
      bool on = screen_dim_strips_report(g);
      snprintf(tmp, sizeof tmp, "%s framed %lux%lu box %lu,%lu %lux%lu",
               on ? "on" : "off",
               (unsigned long)g[0], (unsigned long)g[1],
               (unsigned long)g[2], (unsigned long)g[3],
               (unsigned long)g[4], (unsigned long)g[5]);
      table_row(b, "VP5 strips", tmp);
   }
   table_row(b, "Video player", videoplayer_status());
   table_row(b, "F-code", fcodeLastExchange());
}

/* Audio. */
static void status_audio(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

#ifdef DEBUG
   snprintf(tmp, sizeof tmp, "%s %luHz q%lu pk%lu blk%lu ur%lu %s",
            audio_owner_name(), (unsigned long)audio_rate(),
            (unsigned long)audio_queued_frames(), (unsigned long)audio_peak(),
            (unsigned long)audio_blocks_played(),
            (unsigned long)audio_underruns(), audio_sink_name());
#else
   snprintf(tmp, sizeof tmp, "%s %luHz q%lu blk%lu ur%lu %s",
            audio_owner_name(), (unsigned long)audio_rate(),
            (unsigned long)audio_queued_frames(),
            (unsigned long)audio_blocks_played(),
            (unsigned long)audio_underruns(), audio_sink_name());
#endif
   table_row(b, "Audio", tmp);
}

/* Serial redirect and modem. */
static void status_serial(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   serial_redirect_status(tmp, sizeof tmp);
   table_row(b, "Serial", tmp);
#ifdef DEBUG
   {
      static char sl[6200];
      serial_redirect_log(sl, sizeof sl);
      table_row(b, "Serial log", sl);
   }
#endif
   modem_status(tmp, sizeof tmp);
   table_row(b, "Modem", tmp);
}

/* Beeb storage and SMB share. */
static void status_storage(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   table_row(b, "Beeb storage", filesystemStorageOnUsb() ? "USB drive"
                               : filesystemStorageOnSmb() ? "SMB share" : "SD card");
   const char *folder = filesystemStorageFolderState();
   if (folder != NULL) {
      const char *cfg = config_get("beeb_folder");
      snprintf(tmp, sizeof tmp, "%.64s: %s", filesystemStorageFolder()[1] != '\x7f'
               ? filesystemStorageFolder() : (cfg != NULL ? cfg : ""), folder);
      table_row(b, "Beeb folder", tmp);
   }
   if (smb_client_configured()) {
      smb_client_status(tmp, sizeof tmp);
      table_row(b, "SMB share", tmp);
   }
}

/* Telnetd. */
static void status_telnetd(ws_strbuf_t *b, const status_ctx_t *ctx)
{

   {
      static char tl[1024];                     /* with telnetd_debug=1 the row runs well past tmp's 256 */
      telnetd_status(tl, sizeof tl);
      table_row(b, "Telnetd", tl);
   }
   if (telnetd_debug()) {                      /* telnetd_debug=1 in Pi1MHz.cfg */
      char tt[192];
      telnetd_tcp_status(tt, sizeof tt);
      table_row(b, "Telnetd TCP", tt);
   }
}

/* USB. */
static void status_usb(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   if (usb_is_host()) {
      char m[64];
      usb_mouse_status(m, sizeof m);
      snprintf(tmp, sizeof tmp, "host, mouse %s", m);
      table_row(b, "USB", tmp);
      usb_storage_status(tmp, sizeof tmp);
      table_row(b, "USB drive", tmp);
   } else {
      table_row(b, "USB", "device (MTP)");
   }
}

/* HDMI audio. */
static void status_hdmi_audio(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   snprintf(tmp, sizeof tmp, "mai %08lx hsm %lu pix %lu",
            (unsigned long)hdmi_audio_mai_ctl(), (unsigned long)hdmi_audio_hsm_hz(),
            (unsigned long)hdmi_audio_pixel_hz());
   table_row(b, "HDMI audio", tmp);
}

/* SCSI and bus diagnostics. */
static void status_scsi_bus(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];   /* the Bus diag row peaks ~120 chars with 10-digit counters (the Telnetd row has its own) */

#ifdef DEBUG
   {
      snprintf(tmp, sizeof tmp, "%lu ACK timeouts, audio service max %lu us, ACK wait max %lu us",
               (unsigned long)hd_ack_timeouts, (unsigned long)hd_service_max_us,
               (unsigned long)hd_ack_wait_max_us);
      table_row(b, "SCSI", tmp);
   }
#endif
#ifdef DEBUG
   /* SCSI bus diagnostics: event counters, engine state, last CDB. */
   snprintf(tmp, sizeof tmp,
            "sel %lu wr %lu rd %lu st %u fl %06lx cdb %02x%02x%02x%02x%02x%02x n%lu x%lu",
            (unsigned long)hd_ev_sel, (unsigned long)hd_ev_writes, (unsigned long)hd_ev_reads,
            (unsigned int)scsiDiagState(), (unsigned long)hd_diag_flags(),
            scsiDiagCdb[0], scsiDiagCdb[1], scsiDiagCdb[2], scsiDiagCdb[3], scsiDiagCdb[4], scsiDiagCdb[5],
            (unsigned long)scsiDiagCmdCount, (unsigned long)scsiDiagXfer);
   table_row(b, "Bus diag", tmp);
#else
   /* Release: just the live engine state and adapter flags - reading them
      costs nothing, and during a wedge this row is the only witness to
      which side of the handshake dropped the completion. */
   snprintf(tmp, sizeof tmp, "st %u fl %06lx nirq %08lx ovr %lu",
            (unsigned int)scsiDiagState(), (unsigned long)hd_diag_flags(),
            (unsigned long)Pi1MHz_nIRQ_diag(), (unsigned long)Pi1MHz_fiq_overruns);
   table_row(b, "Bus diag", tmp);
#endif
}

/* BREAK forensics. */
static void status_break(ws_strbuf_t *b, const status_ctx_t *ctx)
{

   {
      /* BREAK forensics (Pi1MHz_break, stamped once per Beeb reset in the
         nRST IRQ, the poll loop's re-init, the first helper select and the
         first VDU byte): read on demand.  missed = resets the IRQ saw but
         the poll loop never re-initialised for; held = nRST low time as the
         poll loop saw it; helper/vdu are from the nRST edge, "-" = not yet. */
      volatile const Pi1MHz_break_t *bk = &Pi1MHz_break;
      char row[256];             /* longer than tmp: eleven fields */
      if (bk->edges == 0u) {
         snprintf(row, sizeof row, "no reset seen since boot");
      } else {
         /* Every interval is "stamp - last nRST edge"; a stamp from before
            that edge (a bouncing key, or nothing since it yet) prints "-". */
         char is[16], hd[16], hs[16], vs[16], os[16];
         uint32_t missed = (bk->edges > bk->inits) ? bk->edges - bk->inits : 0u;
         #define SINCE_RST(buf, stamp, valid) do { \
            int32_t d_ = (int32_t)((stamp) - bk->rst_us); \
            if (!(valid) || d_ < 0) snprintf(buf, sizeof buf, "-"); \
            else if (d_ < 1000) snprintf(buf, sizeof buf, "%ld us", (long)d_); \
            else snprintf(buf, sizeof buf, "%lu.%lu ms", (unsigned long)(d_ / 1000), (unsigned long)((d_ % 1000) / 100)); } while (0)
         SINCE_RST(is, bk->init_start_us, true);
         SINCE_RST(hd, bk->release_us, true);
         SINCE_RST(hs, bk->helper_us, !bk->helper_pending);
         SINCE_RST(vs, bk->vdu_us, !bk->vdu_pending);
         SINCE_RST(os, Pi1MHz_fiq_ovr_first_us, Pi1MHz_fiq_ovr_first_us != 0u);
         #undef SINCE_RST
         snprintf(row, sizeof row,
                  "edges %lu inits %lu missed %lu | rst->init %s, init %lu us, held %s, helper %s, vdu %s, ovr +%lu first %s | worst init %lu us, worst rst->init %lu us, margin %ld ms",
                  (unsigned long)bk->edges, (unsigned long)bk->inits, (unsigned long)missed,
                  is,
                  (unsigned long)(bk->init_end_us - bk->init_start_us),
                  hd, hs, vs,
                  (unsigned long)(Pi1MHz_fiq_overruns - bk->ovr_at_rst), os,
                  (unsigned long)bk->init_max_us,
                  (unsigned long)bk->rst_start_max_us,
                  (long)((bk->margin_min_us == INT32_MAX) ? 0 : bk->margin_min_us / 1000));
      }
      table_row(b, "BREAK", row);
#ifdef DEBUG
      {
         /* The ring as it stands: each slot's 5-bit tag (slot in the low 3
            bits, lap in the top 2) and the consumer's tag C.  A producer
            that restarted with the consumer shows the lap-3 fill with a
            run of lap-0 entries; anything else is out of step. */
         unsigned int cpsr = _disable_interrupts_cspr();   /* only the mode switch needs FIQ off */
         uint32_t ctag = _fiq_get_consumer();
         _restore_cpsr(cpsr);
         uint32_t t[Pi1MHz_POST_SLOTS];
         for (unsigned s = 0; s < Pi1MHz_POST_SLOTS; s++)     /* single-word reads: no exclusion */
            t[s] = Pi1MHz_post_ring[s] >> 27;
         snprintf(row, sizeof row, "tags %02lx %02lx %02lx %02lx %02lx %02lx %02lx %02lx  C %02lx (slot %lu lap %lu)",
                  (unsigned long)t[0], (unsigned long)t[1], (unsigned long)t[2], (unsigned long)t[3],
                  (unsigned long)t[4], (unsigned long)t[5], (unsigned long)t[6], (unsigned long)t[7],
                  (unsigned long)(ctag >> 27), (unsigned long)((ctag >> 27) & 7u), (unsigned long)(ctag >> 30));
         table_row(b, "Ring", row);
      }
#endif
   }
}

/* Lockup forensics: previous boot, reset reason, last fault. */
static void status_boot_forensics(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   {
      /* Lockup forensics: where the previous boot attempt died (only shown
         when it did die short of the main loop), and the last CPU fault
         since power-on, persisted across the post-exception reboot. */
      boot_stage_t prev = RPI_BootStagePrevious();
      uint32_t det = RPI_BootDetailPrevious();
      if (prev != 0u && prev != BOOT_STAGE_RUNNING) {
         if (det != 0u && det < 256u)
            snprintf(tmp, sizeof tmp, "PREVIOUS BOOT DIED AT STAGE %u of %u in init %lu (%s)",
                     (unsigned int)prev, (unsigned int)BOOT_STAGE_RUNNING,
                     (unsigned long)(det - 1u), Pi1MHz_EmulatorName((unsigned int)(det - 1u)));
         else
            snprintf(tmp, sizeof tmp, "PREVIOUS BOOT DIED AT STAGE %u of %u",
                     (unsigned int)prev, (unsigned int)BOOT_STAGE_RUNNING);
         table_row(b, "Boot", tmp);
      } else if (prev == BOOT_STAGE_RUNNING && det != 0u && det != 0xFDu) {
         /* The previous session ended by reset while running. Decode where
            it was: poll callback (det>=256), the RST re-init pass entry
            (0xFE = in config_load), or an init during that pass. 0xFD is
            the deliberate-/reboot marker - silent. */
         if (det >= 256u)
            snprintf(tmp, sizeof tmp, "previous session died in poll callback %lu",
                     (unsigned long)((det >> 8) - 1u));
         else if (det == 0xFEu)
            snprintf(tmp, sizeof tmp, "previous session died in RST re-init (config load)");
         else
            snprintf(tmp, sizeof tmp, "previous session died in RST re-init at init %lu (%s)",
                     (unsigned long)(det - 1u), Pi1MHz_EmulatorName((unsigned int)(det - 1u)));
         table_row(b, "Boot", tmp);
      }
      {
         unsigned int rr = RPI_ResetReason();
         snprintf(tmp, sizeof tmp, "%03x%s", rr, (rr & 0x20u) ? " (watchdog)" : "");
         table_row(b, "Reset reason", tmp);
      }
      if (RPI_MailboxSilent())
         table_row(b, "VideoCore", "not answering (property calls skipped)");
      const volatile unsigned int *cr = RPI_LastCrash();
      if (cr) {
         snprintf(tmp, sizeof tmp,
                  "%c at pc %08lx spsr %08lx dfar %08lx dfsr %08lx stage %lu count %lu",
                  (char)cr[1], (unsigned long)cr[2], (unsigned long)cr[3],
                  (unsigned long)cr[4], (unsigned long)cr[5],
                  (unsigned long)cr[6], (unsigned long)cr[7]);
         table_row(b, "Last fault", tmp);
      }
   }
}

/* Main loop rate (and DEBUG poll/SD timing). */
static void status_main_loop(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   {
      /* Main-loop passes a second since the last /status read: how much time the pollers'
         idle paths take (fewer passes = more spent each pass).  Read it twice, the Pi idle. */
      static uint32_t last_passes, last_us;
      uint32_t passes = Pi1MHz_poll_passes, now = RPI_GetSystemTime();
      uint32_t dus = now - last_us;
      if (last_us != 0u && dus != 0u)
         snprintf(tmp, sizeof tmp, "%lu passes/s over %lu ms",
                  (unsigned long)((uint64_t)(passes - last_passes) * 1000000u / dus),
                  (unsigned long)(dus / 1000u));
      else
         snprintf(tmp, sizeof tmp, "read again for the rate");
      last_passes = passes;
      last_us = now;
      table_row(b, "Main loop", tmp);
   }
#ifdef DEBUG
   {
      /* max run per poll slot, reset on read.  Named, not numbered: the row
         is positional, so adding any poller renumbers the rest.  Every
         poller is read - and so reset - whether or not it fits, and the row
         has its own buffer: fifteen "name:us " fields overran the shared
         144-byte tmp, so the late-registered pollers (wifi and audio among
         them) were never shown or reset. */
      char row[320];
      size_t o = 0;
      row[0] = '\0';
      for (unsigned int i = 0; i < Pi1MHz_poll_count(); i++) {
         unsigned long us = (unsigned long)Pi1MHz_poll_max_us(i, true);
         if (o < sizeof row - 1u) {
            int n = snprintf(row + o, sizeof row - o, "%s:%lu ", Pi1MHz_poll_name(i), us);
            o += (n > 0) ? (size_t)n : 0u;
            if (o >= sizeof row)
               o = sizeof row - 1u;
         }
      }
      table_row(b, "Poll max us", row);
   }
   {
      /* KB/s without a 64-bit constant: bytes/ms = ~KB/s within 2.4% */
      uint32_t ms = sd_pio_us / 1000u;
      snprintf(tmp, sizeof tmp, "%lu KB in %lu ms = %lu KB/s (PIO loop only)",
               (unsigned long)(sd_pio_bytes / 1024u), (unsigned long)ms,
               ms ? (unsigned long)(sd_pio_bytes / 1024u * 1000u / ms) : 0ul);
   }
   table_row(b, "SD data", tmp);
#endif
}

/* Boot timing. */
static void status_boot_time(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   {
      /* Boot timing, stamped during init and read on demand.  Pre-kernel is
         the free-running system timer's value on entry to kernel_main: the
         GPU firmware load and the kernel image read, neither of which any
         other counter here can see. */
      unsigned long pre  = (unsigned long)(Pi1MHz_boot_entry_us / 1000u);
      unsigned long init = (unsigned long)((Pi1MHz_boot_poll_us
                                            - Pi1MHz_boot_entry_us) / 1000u);
      /* Only meaningful from a cold or watchdog boot: a kernel.now chain-boot
         inherits a timer that has been running since the original power-on,
         so the entry stamp is an uptime, not a firmware load.  The outgoing
         kernel leaves a marker in low RAM that says so (RPI_ChainBootMark). */
      if (RPI_ChainBooted())
         snprintf(tmp, sizeof tmp,
                  "pre-kernel n/a (chain-boot, jump %lu ms), kernel->poll %lu ms",
                  (unsigned long)(RPI_ChainBootJumpUs() / 1000u), init);
      else
         snprintf(tmp, sizeof tmp, "pre-kernel %lu ms, kernel->poll %lu ms",
                  pre, init);
      table_row(b, "Boot time", tmp);
   }
   {
      /* Every emulator whose init took a millisecond or more, worst first -
         the ones that decide when the Beeb can first be served. */
      unsigned int n = Pi1MHz_emulator_count();
      unsigned int order[32];
      unsigned int cnt = 0u;
      size_t o = 0u;
      for (unsigned int i = 0u; i < n && cnt < 32u; i++)
         if (Pi1MHz_boot_init_us[i] >= 1000u)
            order[cnt++] = i;
      for (unsigned int i = 0u; i + 1u < cnt; i++)
         for (unsigned int j = i + 1u; j < cnt; j++)
            if (Pi1MHz_boot_init_us[order[j]] > Pi1MHz_boot_init_us[order[i]]) {
               unsigned int t = order[i]; order[i] = order[j]; order[j] = t;
            }
      tmp[0] = '\0';
      for (unsigned int i = 0u; i < cnt && o < sizeof tmp - 24u; i++)
         o += (size_t)snprintf(tmp + o, sizeof tmp - o, "%s:%lu ",
                               Pi1MHz_EmulatorName(order[i]),
                               (unsigned long)(Pi1MHz_boot_init_us[order[i]] / 1000u));
      if (cnt == 0u)
         snprintf(tmp, sizeof tmp, "(none over 1 ms)");
      table_row(b, "Boot init ms", tmp);
   }
}

/* Chip packet counts. */
static void status_chip_pktcnts(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   {
      /* The chip's own view of the air.  rx_good is what it actually received;
         compare its movement with "Frames received" above to tell a frame that
         never arrived from one we failed to deliver.  rx_bad counts frames the
         radio saw but could not decode - on-air corruption, which no host-side
         counter can show. */
      uint32_t pk[5];

      if (sdio_runtime_get_pktcnts(pk)) {
         snprintf(tmp, sizeof tmp, "rx %lu good / %lu bad, tx %lu good / %lu bad",
                  (unsigned long)pk[0], (unsigned long)pk[1],
                  (unsigned long)pk[2], (unsigned long)pk[3]);
         table_row(b, "Chip packet counts", tmp);
      }
   }
}

/* HTTP port and SD card free space. */
static void status_http_sd(ws_strbuf_t *b, const status_ctx_t *ctx)
{
   char tmp[256];

   snprintf(tmp, sizeof tmp, "%u",
            (unsigned int)((ctx->cfg != NULL) ? ctx->cfg->http_port : 80u));
   table_row(b, "HTTP port", tmp);

   if (ws_sd_free_request()) {   /* /status shows it: refresh in background */
      snprintf(tmp, sizeof tmp, "%lu MB free",
               (unsigned long)g_ws_sd_free_mb);
      table_row(b, "SD card", tmp);
   } else {
      /* webserver_poll refreshes the cache in the background; in the
         narrow window before the first refresh has run, just say so
         rather than stalling the TCP callback on f_getfree. */
      table_row(b, "SD card", "(querying)");
   }
}

typedef struct {
   const char *name;
   void (*fn)(ws_strbuf_t *b, const status_ctx_t *ctx);
} status_section_t;

/* In page order: the host scripts that grep /status depend on it. */
static const status_section_t status_sections[] = {
   { "firmware", status_firmware },
   { "wifi_link", status_wifi_link },
   { "network", status_network },
   { "wifi_counters", status_wifi_counters },
   { "txglom", status_txglom },
   { "sdio_diag", status_sdio_diag },
   { "chip_iovars", status_chip_iovars },
   { "video", status_video },
   { "audio", status_audio },
   { "serial", status_serial },
   { "storage", status_storage },
   { "telnetd", status_telnetd },
   { "usb", status_usb },
   { "hdmi_audio", status_hdmi_audio },
   { "scsi_bus", status_scsi_bus },
   { "break", status_break },
   { "boot_forensics", status_boot_forensics },
   { "main_loop", status_main_loop },
   { "boot_time", status_boot_time },
   { "chip_pktcnts", status_chip_pktcnts },
   { "http_sd", status_http_sd },
};

static bool route_status(ws_conn_t *c)
{
   status_ctx_t s;
   ws_strbuf_t  b;

   s.cfg = wifi_get_config();
   s.lw  = wifi_lwip_get_context();
   s.rs  = sdio_runtime_get_status();

   sb_init(&b);
   page_open(&b, "Status");
   sb_puts(&b, "<h1>Status</h1><div class=\"card\"><table>");

   for (size_t i = 0; i < sizeof status_sections / sizeof status_sections[0]; i++)
      status_sections[i].fn(&b, &s);

   sb_puts(&b, "</table></div>");
   sb_puts(&b, "<p><a href=\"/files/\">Browse files &rarr;</a> &middot; "
               "<a href=\"/reboot\">Reboot the Pi</a></p>");
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

/* ------------------------------------------------------------------ */
/* Framebuffer view                                                    */
/* ------------------------------------------------------------------ */

static bool route_framebuffer(ws_conn_t *c)
{
   framebuffer_export_info_t info;
   ws_strbuf_t               b;

   sb_init(&b);
   page_open(&b, "Framebuffer");
   sb_puts(&b, "<h1>Framebuffer</h1>");

   if (!framebuffer_export_get_info(&info)
       || info.width == 0u || info.height == 0u) {
      sb_puts(&b, "<div class=\"card\"><p class=\"err\">"
                  "The framebuffer is not available - the Pi VDU may be "
                  "inactive.</p></div>");
      page_close(&b);
      return ws_finish_html(c, 200, "OK", &b);
   }

   sb_puts(&b, "<div class=\"card\">");
   sb_printf(&b, "<p class=\"muted\">%lu &times; %lu pixels, %lu bpp</p>",
             (unsigned long)info.width,
             (unsigned long)info.height,
             (unsigned long)info.bits_per_pixel);
   sb_puts(&b,
      "<p><img src=\"/framebuffer.bmp\" alt=\"Pi VDU framebuffer\" "
      "style=\"max-width:100%;image-rendering:pixelated;"
      "border:1px solid #ccc;background:#000\"></p>"
      "<p><a href=\"/framebuffer\">Refresh</a></p></div>");
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

/* Serve the current framebuffer as a 24-bit BMP.  Only the HTTP header
   and the 54-byte BMP header are built up front; the pixel rows are
   generated on demand by conn_pump() (state CONN_SEND_FB), so the
   conversion is spread across ticks instead of run as one long burst. */
static bool route_framebuffer_bmp(ws_conn_t *c)
{
   framebuffer_export_info_t info;
   char     header[160];
   uint8_t *out;
   uint8_t *bmp;
   uint32_t row_padded;
   uint32_t pixel_bytes;
   uint32_t total;
   uint32_t bytes_per_pixel;
   size_t   hdr_len;
   int      hn;

   if (!framebuffer_export_get_info(&info)
       || info.width == 0u || info.height == 0u || info.address == 0u)
      return ws_error(c, 503, "Service Unavailable",
                      "The framebuffer is not available.");

   if (info.bits_per_pixel != 8u && info.bits_per_pixel != 16u
       && info.bits_per_pixel != 32u)
      return ws_error(c, 501, "Not Implemented",
                      "This framebuffer colour depth cannot be exported.");

   if (info.width > 8192u || info.height > 8192u)
      return ws_error(c, 503, "Service Unavailable",
                      "The framebuffer is too large to export.");

   /* Each source row must lie wholly within the framebuffer region. */
   bytes_per_pixel = info.bits_per_pixel / 8u;
   if (info.pitch < info.width * bytes_per_pixel
       || info.size < info.pitch * info.height)
      return ws_error(c, 503, "Service Unavailable",
                      "The framebuffer geometry is inconsistent.");

   row_padded = (info.width * 3u + 3u) & ~3u;
   if (row_padded > sizeof c->dl_buf)        /* one row per stream chunk */
      return ws_error(c, 503, "Service Unavailable",
                      "The framebuffer is too wide to export.");
   pixel_bytes = row_padded * info.height;
   total       = 54u + pixel_bytes;
   if (total > WS_FB_BMP_MAX)
      return ws_error(c, 503, "Service Unavailable",
                      "The framebuffer is too large to export.");

   hn = snprintf(header, sizeof header,
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: image/bmp\r\n"
                 "Content-Length: %lu\r\n"
                 "Cache-Control: no-store\r\n"
                 "%s"
                 "\r\n",
                 (unsigned long)total, ws_connection_hdr(c));
   if (hn <= 0 || (size_t)hn >= sizeof header)
      return ws_error(c, 500, "Internal Server Error",
                      "Could not build the image header.");
   hdr_len = (size_t)hn;

   /* out holds only the HTTP header + the 54-byte BMP header; the pixel
      rows are streamed afterwards by conn_pump(). */
   out = malloc(hdr_len + 54u);
   if (out == NULL)
      return ws_error(c, 500, "Internal Server Error",
                      "Out of memory rendering the framebuffer.");

   memcpy(out, header, hdr_len);
   bmp = out + hdr_len;
   memset(bmp, 0, 54u);

   /* BMP file header (14 bytes) + BITMAPINFOHEADER (40 bytes). */
   bmp[0] = 'B';
   bmp[1] = 'M';
   ws_store_u32(&bmp[2], total);
   ws_store_u32(&bmp[10], 54u);          /* offset to pixel data */
   ws_store_u32(&bmp[14], 40u);          /* DIB header size */
   ws_store_u32(&bmp[18], info.width);
   ws_store_u32(&bmp[22], info.height);  /* positive height = bottom-up */
   bmp[26] = 1;                          /* colour planes */
   bmp[28] = 24;                         /* bits per pixel */
   ws_store_u32(&bmp[34], pixel_bytes);
   ws_store_u32(&bmp[38], 2835u);        /* ~72 DPI (x) */
   ws_store_u32(&bmp[42], 2835u);        /* ~72 DPI (y) */

   free(c->out);
   c->out = (char *)out;
   c->out_len = hdr_len + 54u;
   c->out_sent = 0u;
   c->bytes_queued = 0u;
   c->bytes_acked = 0u;
   c->fb_info = info;
   c->fb_row = 0u;
   c->fb_stale = false;
   c->dl_buf_len = 0u;
   c->dl_buf_sent = 0u;
   c->state = CONN_SEND_FB;
   conn_pump(c);
   return true;
}

/* ------------------------------------------------------------------ */
/* /audio.wav - the last ~0.35 s the audio producer wrote, as a WAV    */
/* ------------------------------------------------------------------ */

#define WS_AUDIO_WAV_FRAMES 16384u

static bool route_audio_wav(ws_conn_t *c)
{
   uint32_t rate = audio_rate();
   if (rate == 0u)
      return ws_error(c, 503, "Service Unavailable", "No audio producer is active.");

   uint32_t pcm_bytes = WS_AUDIO_WAV_FRAMES * 4u;
   ws_strbuf_t r;
   sb_init(&r);
   sb_printf(&r,
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: audio/wav\r\n"
             "Content-Length: %lu\r\n"
             "Cache-Control: no-store\r\n"
             "%s"
             "\r\n",
             (unsigned long)(44u + pcm_bytes), ws_connection_hdr(c));

   uint8_t hdr[44];
   memcpy(hdr, "RIFF", 4);      ws_store_u32(&hdr[4], 36u + pcm_bytes);
   memcpy(&hdr[8], "WAVEfmt ", 8); ws_store_u32(&hdr[16], 16u);
   hdr[20] = 1; hdr[21] = 0;    /* PCM */
   hdr[22] = 2; hdr[23] = 0;    /* stereo */
   ws_store_u32(&hdr[24], rate);
   ws_store_u32(&hdr[28], rate * 4u);
   hdr[32] = 4; hdr[33] = 0;    /* block align */
   hdr[34] = 16; hdr[35] = 0;   /* bits */
   memcpy(&hdr[36], "data", 4); ws_store_u32(&hdr[40], pcm_bytes);
   sb_write(&r, (const char *)hdr, sizeof hdr);

   int16_t *pcm = malloc(pcm_bytes);
   if (pcm == NULL || r.failed) {
      free(pcm);
      sb_free(&r);
      return ws_oom(c);
   }
   audio_ring_snapshot(pcm, WS_AUDIO_WAV_FRAMES);
   sb_write(&r, (const char *)pcm, pcm_bytes);
   free(pcm);
   return ws_install_response(c, &r, CONN_SEND_MEM);
}

/* ------------------------------------------------------------------ */
/* /bbc                                                                */
/* ------------------------------------------------------------------ */

/* The answer to a /bbc request, or with wait=1 on a POST that started something, nothing yet:
   webserver_poll sends GET /bbc's status once the probe is done, so the client needn't poll.
   One request is held at a time; another is answered at once, as without wait. */
static bool bbc_answer(ws_conn_t *c, bool post, const char *q, int status, char *text)
{
   ws_strbuf_t b;
   if (status == 0) {
      free(text);
      return ws_error(c, 404, "Not Found", "No such page.");
   }
   if (g_ws_bbc_wait == NULL && ramprobe_api_hold(post, q, status)) {
      free(text);
      c->state = CONN_BBC_WAIT;
      c->poll_count = 0;
      g_ws_bbc_wait = c;
      return true;
   }
   sb_init(&b);
   sb_puts(&b, text);
   free(text);
   return ws_finish_typed(c, status, status == 200 ? "OK" : "Error", "application/json", &b);
}

/* A /bbc/shared body, all in and already where it goes: {"written":n}. */
static bool bbc_shared_done(ws_conn_t *c)
{
   ws_strbuf_t b;
   char text[32];
   snprintf(text, sizeof text, "{\"written\":%lu}\n", (unsigned long)c->bbc_need);
   sb_init(&b);
   sb_puts(&b, text);
   return ws_finish_typed(c, 200, "OK", "application/json", &b);
}

/* POST /bbc/shared?offset=: a body of any size that fits, straight into shared memory as it
   arrives, with no stop.  Content-Length framing only: a Transfer-Encoding is refused, since
   the length is checked against shared memory before a byte is taken.  A client that sent
   "Expect: 100-continue" gets the 100 once the request has passed those checks. */
static bool bbc_shared_begin(ws_conn_t *c, const char *q, int body_at)
{
   char hdr[24];
   unsigned long cl = 0;
   char *end = NULL;
   uint8_t *dest = NULL;
   char err[160];
   if (ws_find_header(c->reqhdr, c->reqhdr_len, "Transfer-Encoding", hdr, sizeof hdr))
      return ws_error(c, 400, "Bad Request", "POST /bbc/shared takes a Content-Length body, not a Transfer-Encoding.");
   /* A value too long for hdr comes back cut short, so it is refused, not read. */
   if (ws_find_header(c->reqhdr, c->reqhdr_len, "Content-Length", hdr, sizeof hdr)
       && strlen(hdr) + 2u <= sizeof hdr && hdr[0] >= '0' && hdr[0] <= '9')
      cl = strtoul(hdr, &end, 10);
   if (end == NULL || *end != '\0')
      cl = 0;
   int status = ramprobe_api_shared(q, cl, &dest, err, sizeof err);
   if (status == 0)
      return ws_error(c, 404, "Not Found", "No such page.");
   if (status != 200) {
      ws_strbuf_t b;
      sb_init(&b);
      sb_puts(&b, err);
      return ws_finish_typed(c, status, "Error", "application/json", &b);
   }
   ws_send_100_continue_if_expected(c);
   size_t already = ((size_t)body_at < c->reqhdr_len) ? (c->reqhdr_len - (size_t)body_at) : 0u;
   size_t take = already < cl ? already : (size_t)cl;
   memcpy(dest, c->reqhdr + body_at, take);
   c->bbc_dest = dest;
   c->bbc_shared = true;
   c->bbc_have = (uint32_t)take;
   c->bbc_need = (uint32_t)cl;
   if (take < cl) {
      c->state = CONN_RECV_BBC;
      return true;
   }
   return bbc_shared_done(c);
}

/* Body bytes for CONN_RECV_BBC, into dl_buf or shared memory: how many it took. */
static size_t bbc_body_take(ws_conn_t *c, const uint8_t *data, size_t len)
{
   size_t need = c->bbc_need - c->bbc_have;
   size_t take = (len < need) ? len : need;
   memcpy(c->bbc_dest + c->bbc_have, data, take);
   c->bbc_have += (uint32_t)take;
   return take;
}

/* A body, all in: a /bbc/shared one is already where it goes; a /bbc/poke one is poked. */
static bool bbc_body_done(ws_conn_t *c)
{
   if (c->bbc_shared)
      return bbc_shared_done(c);
   char *text = malloc(RAMPROBE_API_OUT);
   if (text == NULL)
      return ws_oom(c);
   int status = ramprobe_api_body("/bbc/poke", c->bbc_query, c->dl_buf, c->bbc_need, text, RAMPROBE_API_OUT);
   return bbc_answer(c, true, c->bbc_query, status, text);
}

/* /bbc and /bbc/... - the RAM probe (ramprobe_api.c).  POST /bbc/poke may carry its bytes as
   the body (Content-Length, raw) instead of hex= in the URL, whose length caps it near 200.
   POST /bbc/shared always does, and its body may be any size that fits in shared memory. */
static bool route_bbc(ws_conn_t *c, bool post, const char *path, const char *query, int body_at)
{
   const char *q = query != NULL ? query + 1 : NULL;
   char cl_hdr[24];
   c->bbc_shared = false;
   c->bbc_dest = c->dl_buf;
   if (post && strcmp(path, "/bbc/shared") == 0)
      return bbc_shared_begin(c, q, body_at);
   if (post && strcmp(path, "/bbc/poke") == 0 && (q == NULL || strstr(q, "hex=") == NULL)
       && ws_find_header(c->reqhdr, c->reqhdr_len, "Content-Length", cl_hdr, sizeof cl_hdr)) {
      char *end;
      unsigned long cl = strtoul(cl_hdr, &end, 10);
      if (*end == '\0' && cl > 0u) {
         _Static_assert(RAMPROBE_API_BODY_MAX <= WS_FILE_CHUNK, "a poke body is gathered in dl_buf");
         if (cl > RAMPROBE_API_BODY_MAX)
            return ws_error(c, 413, "Payload Too Large", "A poke's body is 32 KB at most.");
         size_t already = ((size_t)body_at < c->reqhdr_len) ? (c->reqhdr_len - (size_t)body_at) : 0u;
         size_t take = already < cl ? already : (size_t)cl;
         memcpy(c->dl_buf, c->reqhdr + body_at, take);
         /* Kept while the body arrives; refused rather than cut short if it won't fit, since a
            truncated query could lose or change its last parameter (addr=, rung=). */
         if (strlen(q != NULL ? q : "") >= sizeof c->bbc_query)
            return ws_error(c, 414, "URI Too Long", "A body poke's query is 255 characters at most.");
         c->bbc_have = (uint32_t)take;
         c->bbc_need = (uint32_t)cl;
         strlcpy(c->bbc_query, q != NULL ? q : "", sizeof c->bbc_query);
         if (take < cl) {
            c->state = CONN_RECV_BBC;
            return true;
         }
         return bbc_body_done(c);
      }
   }
   char *text = malloc(RAMPROBE_API_OUT);
   if (text == NULL)
      return ws_oom(c);
   int status = ramprobe_api(post, path, q, text, RAMPROBE_API_OUT);
   return bbc_answer(c, post, q, status, text);
}

/* /probe - the RAM probe for a person (probe_page.c). */
static bool route_probe(ws_conn_t *c)
{
   ws_strbuf_t b;

   sb_init(&b);
   page_open(&b, "Probe");
   if (ramprobe_state() == RP_OFF) {
      sb_puts(&b, probe_page_off);
   } else {
      for (const char *const *part = probe_page_body; *part != NULL; part++)
         sb_puts(&b, *part);
   }
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

/* ------------------------------------------------------------------ */
/* Reboot                                                              */
/* ------------------------------------------------------------------ */

static bool route_reboot_confirm(ws_conn_t *c)
{
   ws_strbuf_t b;

   sb_init(&b);
   page_open(&b, "Reboot");
   sb_puts(&b,
      "<h1>Reboot the Pi1MHz</h1>"
      "<div class=\"card\">"
      "<p>This restarts the device.  The BBC will briefly lose its "
      "emulated peripherals, and this web session will drop.</p>"
      "<form method=\"post\" action=\"/reboot\">"
      "<p><input type=\"submit\" value=\"Reboot now\"></p>"
      "</form>"
      "<p><a href=\"/\">Cancel</a></p>"
      "</div>");
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

static bool route_reboot_do(ws_conn_t *c)
{
   ws_strbuf_t b;

   /* Defer the reboot: webserver_poll() carries it out once the delay
      has elapsed, by which time this response page has been sent. */
   g_ws_reboot_pending = true;
   g_ws_reboot_at = Pi1MHz_now_us; /* same clock domain as the deferral
      compare in webserver_poll (pass-cached), or the 1.5s wait never happens */

   sb_init(&b);
   page_open(&b, "Rebooting");
   sb_puts(&b,
      "<h1>Rebooting</h1>"
      "<div class=\"card\">"
      "<p>The Pi1MHz is restarting now.  This page will stop "
      "responding - reconnect in a few seconds.</p>"
      "</div>");
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

/* ------------------------------------------------------------------ */
/* Directory listing                                                   */
/* ------------------------------------------------------------------ */

static int ws_entry_cmp(const void *pa, const void *pb)
{
   const ws_dir_entry_t *a = (const ws_dir_entry_t *)pa;
   const ws_dir_entry_t *b = (const ws_dir_entry_t *)pb;
   if (a->is_dir != b->is_dir)
      return a->is_dir ? -1 : 1;
   return strcasecmp(a->name, b->name);
}

/* True for filenames the /Pi1MHz/disc.html viewer knows how to open:
   DFS floppy images, MMB bundles, old-map ADFS images and BeebSCSI
   LUN images (scsi*.dat).  Used to decorate the file browser
   listing with a [view] link; the viewer re-checks the actual format
   signatures itself, so a false positive here costs one error page. */
static bool ws_is_disc_image_name(const char *name)
{
   const char *ext = strrchr(name, '.');
   if (ext == NULL)
      return false;
   ++ext;
   if (strcasecmp(ext, "ssd") == 0 || strcasecmp(ext, "dsd") == 0
       || strcasecmp(ext, "mmb") == 0 || strcasecmp(ext, "adf") == 0
       || strcasecmp(ext, "adm") == 0 || strcasecmp(ext, "adl") == 0)
      return true;
   return strcasecmp(ext, "dat") == 0 && ws_prefix_ci(name, "scsi", 4u);
}

static bool render_listing(ws_conn_t *c, const char *sdpath)
{
   DIR             dir;
   FILINFO         fno;
   FRESULT         fr;
   ws_dir_entry_t *entries = NULL;
   size_t          count = 0u;
   size_t          cap = 0u;
   bool            truncated = false;
   bool            oom = false;
   size_t          i;
   ws_strbuf_t     b;

   fr = f_opendir(&dir, sdpath);
   if (fr != FR_OK) {
      /* Also the miss path for a file: route_files_get now tries the open
         first and falls through to here, so word this for both. */
      if (fr == FR_NO_PATH || fr == FR_NO_FILE || fr == FR_INVALID_NAME)
         return ws_error(c, 404, "Not Found",
                         "That file or folder does not exist on the SD card.");
      return ws_error(c, 503, "Service Unavailable",
                      "The SD card could not be read.");
   }

   for (;;) {
      fr = f_readdir(&dir, &fno);
      if (fr != FR_OK || fno.fname[0] == '\0')
         break;                     /* fr != FR_OK is checked after the loop */
      if (ws_private_child(sdpath, fno.fname))
         continue;
      if (count >= WS_LISTING_HARD_CAP) {
         truncated = true;
         break;
      }
      if (count >= cap) {
         size_t          ncap = (cap == 0u) ? 64u : cap * 2u;
         ws_dir_entry_t *ne = realloc(entries, ncap * sizeof *ne);
         if (ne == NULL) {
            oom = true;
            break;
         }
         entries = ne;
         cap = ncap;
      }
      strlcpy(entries[count].name, fno.fname, sizeof entries[count].name);
      entries[count].size = (uint32_t)fno.fsize;
      entries[count].is_dir = (fno.fattrib & AM_DIR) != 0u;
      ++count;
   }
   f_closedir(&dir);

   if (oom) {
      free(entries);
      return ws_error(c, 500, "Internal Server Error",
                      "Ran out of memory while listing the folder.");
   }
   if (fr != FR_OK) {
      /* A card error mid-walk is indistinguishable from end-of-directory
         inside the loop; report it rather than render the part we got as
         the whole folder. */
      free(entries);
      return ws_error(c, 503, "Service Unavailable",
                      "The SD card could not be read.");
   }

   if (count > 1u)
      qsort(entries, count, sizeof *entries, ws_entry_cmp);

   sb_init(&b);
   page_open(&b, "Files");
   sb_puts(&b, "<h1>");
   sb_html(&b, sdpath);
   sb_puts(&b, "</h1>");

   sb_puts(&b,
      "<table><tr><th>Name</th><th class=\"r\">Size</th></tr>");

   if (!ws_is_root(sdpath)) {
      char pp[WS_PATH_MAX];
      ws_parent_path(sdpath, pp, sizeof pp);
      sb_puts(&b, "<tr><td><a href=\"");
      append_files_url(&b, pp);
      sb_puts(&b, "\">../</a></td><td class=\"r\"></td></tr>");
   }

   for (i = 0u; i < count; ++i) {
      sb_puts(&b, "<tr><td><a href=\"/files");
      if (!ws_is_root(sdpath))
         sb_urlpath(&b, sdpath);
      sb_putc(&b, '/');
      sb_urlpath(&b, entries[i].name);
      if (entries[i].is_dir)
         sb_putc(&b, '/');
      sb_puts(&b, "\">");
      sb_html(&b, entries[i].name);
      if (entries[i].is_dir)
         sb_putc(&b, '/');
      sb_puts(&b, "</a>");
      if (!entries[i].is_dir && ws_is_disc_image_name(entries[i].name)) {
         /* sb_urlpath also percent-encodes '&' and '=', so the path is
            safe inside a query-string value. */
         sb_puts(&b, " <a class=\"muted\" href=\"/Pi1MHz/disc.html?img=");
         if (!ws_is_root(sdpath))
            sb_urlpath(&b, sdpath);
         sb_putc(&b, '/');
         sb_urlpath(&b, entries[i].name);
         sb_puts(&b, "\">[view&nbsp;contents]</a>");
      }
      sb_puts(&b, "</td><td class=\"r\">");
      if (entries[i].is_dir) {
         sb_puts(&b, "&lt;DIR&gt;");
      } else {
         char hs[32];
         ws_human_size(entries[i].size, hs, sizeof hs);
         sb_html(&b, hs);
      }
      sb_puts(&b, "</td></tr>");
   }
   sb_puts(&b, "</table>");
   if (truncated)
      sb_puts(&b,
         "<p class=\"muted\">Listing truncated &mdash; folder too large.</p>");

   sb_puts(&b,
      "<div class=\"card\" style=\"margin-top:16px\">"
      "<form method=\"post\" enctype=\"multipart/form-data\" action=\"");
   sb_puts(&b, "/files");
   if (!ws_is_root(sdpath))
      sb_urlpath(&b, sdpath);
   sb_putc(&b, '/');
   sb_puts(&b,
      "\"><p>Upload a file into this folder:</p>"
      "<input type=\"file\" name=\"file\" required> "
      "<input type=\"submit\" value=\"Upload\"></form></div>");

   free(entries);
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

/* ------------------------------------------------------------------ */
/* File download                                                       */
/* ------------------------------------------------------------------ */

/* Content-Type for a file a browser may show inline (a PROPFIND-mounted
   view previews text and images instead of forcing a download), or NULL
   for application/octet-stream as an attachment.  The map is
   intentionally small; add entries as they prove useful. */
static const char *ws_content_type(const char *name)
{
   static const struct { char ext[5]; const char *ctype; } map[] = {
      { "txt",  "text/plain; charset=utf-8" },
      { "log",  "text/plain; charset=utf-8" },
      { "md",   "text/plain; charset=utf-8" },
      { "htm",  "text/html; charset=utf-8" },
      { "html", "text/html; charset=utf-8" },
      { "css",  "text/css; charset=utf-8" },
      { "js",   "application/javascript" },
      { "json", "application/json" },
      { "xml",  "application/xml" },
      { "png",  "image/png" },
      { "jpg",  "image/jpeg" },
      { "jpeg", "image/jpeg" },
      { "gif",  "image/gif" },
      { "svg",  "image/svg+xml" },
      { "bmp",  "image/bmp" },
      { "pdf",  "application/pdf" },
      { "wav",  "audio/wav" },
      { "mp3",  "audio/mpeg" },
   };
   const char *ext = strrchr(name, '.');
   size_t      i;

   if (ext == NULL)
      return NULL;
   /* The whole extension: a prefix match served .json as JavaScript and
      .mdx/.mds disc images inline as text. */
   for (i = 0u; i < sizeof map / sizeof map[0]; i++)
      if (strcasecmp(ext + 1, map[i].ext) == 0)
         return map[i].ctype;
   return NULL;
}

/* c->dl_file must already be open and c->dl_open set: the callers open it
   themselves so that a successful open doubles as the "is this a regular
   file?" test.  f_stat and f_open each walk the directory chain linearly -
   ~14 ms apiece on this card's root - and doing both was the single
   biggest stall the web server put on the poll loop. */
static bool start_download(ws_conn_t *c, const char *sdpath)
{
   uint32_t    size;
   uint32_t    body_start = 0u;
   uint32_t    body_len;
   bool        ranged = false;
   char        dname[FF_LFN_BUF + 1];
   const char *src;
   size_t      o = 0u;
   ws_strbuf_t h;

   size = (uint32_t)f_size(&c->dl_file);
   body_len = size;

   /* Range: bytes=... - a single satisfiable range is served as a 206
      so clients can pull sectors out of large disc images (the /Pi1MHz/
      disc.html viewer's whole mode of operation) and resume interrupted
      downloads.  Range is only defined for GET (RFC 9110 §14.2), so a
      HEAD reports the full length.  A truncation-sized header value is
      ignored rather than half-parsed: ws_find_header cuts silently at
      the buffer, and a cut multi-range list could otherwise read as a
      valid single range. */
   if (!c->is_head) {
      char range_hdr[96];
      if (ws_find_header(c->reqhdr, c->reqhdr_len, "Range",
                         range_hdr, sizeof range_hdr)
          && strlen(range_hdr) + 2u <= sizeof range_hdr) {
         switch (ws_parse_range(range_hdr, size, &body_start, &body_len)) {
            case WS_RANGE_OK:
               ranged = true;
               break;
            case WS_RANGE_UNSAT: {
               static const char rbody[] = "Requested range not satisfiable.\n";
               f_close(&c->dl_file);
               c->dl_open = false;
               sb_init(&h);
               sb_printf(&h,
                         "HTTP/1.1 416 Range Not Satisfiable\r\n"
                         "Content-Type: text/plain; charset=utf-8\r\n"
                         "Content-Length: %u\r\n"
                         "Content-Range: bytes */%lu\r\n"
                         "%s"
                         "\r\n",
                         (unsigned int)(sizeof rbody - 1u),
                         (unsigned long)size,
                         ws_connection_hdr(c));
               sb_write(&h, rbody, sizeof rbody - 1u);
               return ws_install_response(c, &h, CONN_SEND_MEM);
            }
            case WS_RANGE_NONE:
            default:
               break;
         }
      }
   }

   if (ranged && f_lseek(&c->dl_file, body_start) != FR_OK) {
      f_close(&c->dl_file);
      c->dl_open = false;
      return ws_error(c, 500, "Internal Server Error",
                      "Seeking within the file failed.");
   }

   c->dl_remaining = body_len;
   c->dl_eof = false;
   c->dl_buf_len = 0u;
   c->dl_buf_sent = 0u;

   /* sanitise the name for the Content-Disposition header */
   for (src = ws_basename(sdpath); *src != '\0' && o + 1u < sizeof dname;
        ++src) {
      char ch = *src;
      if (ch == '"' || ch == '\\' || (unsigned char)ch < 0x20u)
         ch = '_';
      dname[o++] = ch;
   }
   dname[o] = '\0';
   if (o == 0u)
      strlcpy(dname, "download", sizeof dname);

   sb_init(&h);
   {
      /* Anything ws_content_type does not map stays
         application/octet-stream with the attachment hint. */
      const char *ctype = ws_content_type(ws_basename(sdpath));
      const char *cdisp = (ctype != NULL) ? "inline; " : "attachment; ";
      if (ctype == NULL)
         ctype = "application/octet-stream";
      sb_printf(&h,
                "HTTP/1.1 %s\r\n"
                "Content-Type: %s\r\n"
                "Content-Length: %lu\r\n",
                ranged ? "206 Partial Content" : "200 OK",
                ctype, (unsigned long)body_len);
      if (ranged)
         sb_printf(&h, "Content-Range: bytes %lu-%lu/%lu\r\n",
                   (unsigned long)body_start,
                   (unsigned long)(body_start + (body_len - 1u)),
                   (unsigned long)size);
      sb_printf(&h,
                "Accept-Ranges: bytes\r\n"
                "Content-Disposition: %sfilename=\"%s\"\r\n"
                "%s"
                "\r\n",
                cdisp, dname,
                ws_connection_hdr(c));
   }
   if (h.failed) {
      sb_free(&h);
      f_close(&c->dl_file);
      c->dl_open = false;
      return ws_oom(c);
   }

   free(c->out);
   c->out = h.data;            /* ownership transferred */
   c->out_len = h.len;
   c->out_sent = 0u;
   c->bytes_queued = 0u;
   c->bytes_acked = 0u;
   c->state = CONN_SEND_FILE;
   conn_pump(c);
   return true;
}

/* GET /bench.bin - 8 MB of RAM-sourced bytes, for measuring the network path
   alone.  Every real download interleaves FatFs reads with the send, so this
   is the only way to tell a WiFi/lwIP ceiling from an SD one. */
static bool route_bench(ws_conn_t *c)
{
   ws_strbuf_t h;
   const uint32_t size = 8u * 1024u * 1024u;

   sb_init(&h);
   sb_printf(&h,
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: application/octet-stream\r\n"
             "Content-Length: %lu\r\n"
             "Cache-Control: no-store\r\n"
             "%s"
             "\r\n",
             (unsigned long)size, ws_connection_hdr(c));
   if (h.failed) {
      sb_free(&h);
      return ws_oom(c);
   }

   c->dl_open = false;
   c->dl_bench = true;
   c->dl_remaining = size;
   c->dl_eof = false;
   c->dl_buf_len = 0u;
   c->dl_buf_sent = 0u;

   free(c->out);
   c->out = h.data;
   c->out_len = h.len;
   c->out_sent = 0u;
   c->bytes_queued = 0u;
   c->bytes_acked = 0u;
   c->state = CONN_SEND_FILE;
   conn_pump(c);
   return true;
}

#ifdef DEBUG
/* GET /udpblast?host=a.b.c.d&port=5001&mb=8 - prime the UDP blast rig
   (wifi_lwip.c).  Takes lwIP TCP out of the throughput measurement: the
   datagrams travel the ordinary link_output -> hold-queue -> credit-gate
   path, but nothing waits for ACKs.  Measure at the receiver (its byte
   count over its own clock); the /status "UDP blast" row is the
   cross-check.  host is required; port defaults to 5001, mb to 8.
   DEBUG builds only: on a release build anyone on the network could
   point a gigabyte of UDP at any host. */
static bool route_udpblast(ws_conn_t *c, const char *query)
{
   char        val[40];
   ip_addr_t   dst;
   uint32_t    parsed;
   uint16_t    port = 5001u;
   uint32_t    mb = 8u;
   uint32_t    burst = 0u;      /* 0 = rig default (4/pass) */
   uint32_t    datagrams;
   ws_strbuf_t b;

   if (!text_query_param(query, "host", val, sizeof val)
       || !ipaddr_aton(val, &dst))
      return ws_error(c, 400, "Bad Request",
                      "Usage: /udpblast?host=a.b.c.d&port=5001&mb=8&burst=4");
   if (text_query_param(query, "port", val, sizeof val)) {
      if (!text_parse_u32_str(val, 65535u, &parsed) || parsed == 0u)
         return ws_error(c, 400, "Bad Request", "Bad port.");
      port = (uint16_t)parsed;
   }
   if (text_query_param(query, "mb", val, sizeof val)) {
      if (!text_parse_u32_str(val, 1024u, &parsed) || parsed == 0u)
         return ws_error(c, 400, "Bad Request", "Bad mb (1-1024).");
      mb = parsed;
   }
   if (text_query_param(query, "burst", val, sizeof val)) {
      if (!text_parse_u32_str(val, 16u, &parsed) || parsed == 0u)
         return ws_error(c, 400, "Bad Request", "Bad burst (1-16).");
      burst = parsed;
   }
   datagrams = (mb * 1024u * 1024u) / 1472u;
   wifi_lwip_udpblast_start(&dst, port, datagrams, (uint8_t)burst);

   sb_init(&b);
   page_open(&b, "UDP blast");
   sb_printf(&b,
             "<h1>UDP blast</h1><div class=\"card\"><p>Sending %lu datagrams "
             "(%lu MB of 1472-byte payloads, %lu per pass) to %s port %u.  "
             "Progress is on <a href=\"/status\">/status</a>; measure at the "
             "receiver (e.g. iperf -s -u -p %u -i 1).</p></div>",
             (unsigned long)datagrams, (unsigned long)mb,
             (unsigned long)((burst == 0u) ? 4u : burst), ipaddr_ntoa(&dst),
             (unsigned)port, (unsigned)port);
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}
#endif

static bool route_files_get(ws_conn_t *c, const char *rawpath)
{
   char    decoded[WS_PATH_MAX];
   char    sdpath[WS_PATH_MAX];

   if (!text_url_decode(rawpath + 6, decoded, sizeof decoded))   /* skip "/files" */
      return ws_error(c, 400, "Bad Request",
                      "That path is too long.");
   ws_normalize_path(decoded, sdpath, sizeof sdpath);
   if (!ws_path_is_safe(sdpath))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");

   if (ws_is_root(sdpath))
      return render_listing(c, sdpath);

   /* One directory walk, not two.  A successful open IS the "regular
      file" test - FatFs answers FR_NO_FILE for a directory opened
      FA_READ - so the common case resolves the path once.  Anything else
      falls through to the listing, which does its own f_opendir and
      returns 404 when the path does not exist at all. */
   if (f_open(&c->dl_file, sdpath, FA_READ) == FR_OK) {
      c->dl_open = true;
      return start_download(c, sdpath);
   }
   return render_listing(c, sdpath);
}

/* ------------------------------------------------------------------ */
/* File upload (multipart/form-data)                                   */
/* ------------------------------------------------------------------ */

/* Buffers big enough for up_dir + '/' + up_name + NUL, and for that plus the
   ".part" suffix, so neither snprintf below can truncate. */
#define WS_UP_FULL_MAX (WS_PATH_MAX + FF_LFN_BUF + 2u)
#define WS_UP_TMP_MAX  (WS_PATH_MAX + FF_LFN_BUF + 8u)

/* Rebuild the upload's final target and its "<target>.part" temp.  Every
   site (begin, finalise, abort cleanup) derives both from up_dir+up_name so
   they always agree on the names without storing an extra path per conn. */
static void upload_build_paths(const ws_conn_t *c,
                               char *full, size_t full_sz,
                               char *tmp,  size_t tmp_sz)
{
   if (ws_is_root(c->up_dir))
      snprintf(full, full_sz, "/%s", c->up_name);
   else
      snprintf(full, full_sz, "%s/%s", c->up_dir, c->up_name);
   snprintf(tmp, tmp_sz, "%s.part", full);
}

/* Drop the streaming temp on any abort path, leaving a pre-existing target
   untouched.  No-op unless a temp is actually open. */
/* Drop a COPY's staging temp, if any.  The COPY destination itself is only
   touched by the unlink+rename at EOF in ws_copy_step, so an abandoned COPY
   must never leave the user's existing file damaged - mirrors
   upload_discard_temp for the multipart path. */
static void copy_discard_temp(ws_conn_t *c)
{
   if (c->dav_put_tmppath[0] != '\0') {
      (void)f_unlink(c->dav_put_tmppath);
      c->dav_put_tmppath[0] = '\0';
   }
}

static void upload_discard_temp(ws_conn_t *c)
{
   if (c->up_temp_exists) {
      char full[WS_UP_FULL_MAX];
      char tmp[WS_UP_TMP_MAX];
      upload_build_paths(c, full, sizeof full, tmp, sizeof tmp);
      (void)f_unlink(tmp);
      c->up_temp_exists = false;
   }
}

/* ---- kernel.now ----------------------------------------------------------
   A file called kernel.now in the card's root, sent by PUT or by the upload
   form, is not saved: it is gathered in RAM and the Pi restarts into it, as
   when one is copied over MTP.  See chainboot.c. */
static bool ws_is_kernel_now(const char *path)
{
   while (*path == '/')
      path++;
   return strcasecmp(path, "kernel.now") == 0;
}

/* Start gathering an image of expect bytes (0: not known).  NULL on
   success, else the reason, with the HTTP status for it in *status. */
static const char *kn_begin(ws_conn_t *c, uint32_t expect, int *status)
{
   const char *why = chainboot_refusal();
   uint32_t    cap;

   if (why != NULL) {
      *status = 503;
      return why;
   }
   if (expect > CHAINBOOT_MAX_IMAGE) {
      *status = 413;
      return "kernel.now is larger than 4 MB.";
   }
   cap = (expect != 0u) ? ((expect + 63u) & ~63u) : CHAINBOOT_MAX_IMAGE;
   kn_discard(c);
   c->kn_buf = malloc(cap);
   if (c->kn_buf == NULL) {
      *status = 507;
      return "There is no room for kernel.now.";
   }
   c->kn_cap = cap;
   c->kn_len = 0u;
   return NULL;
}

/* False if the image would outgrow its buffer. */
static bool kn_append(ws_conn_t *c, const uint8_t *data, size_t len)
{
   if (len > c->kn_cap - c->kn_len)
      return false;
   memcpy(c->kn_buf + c->kn_len, data, len);
   c->kn_len += (uint32_t)len;
   return true;
}

/* The whole image is here: hand it to chainboot.  NULL on success, else
   the reason, with the HTTP status for it in *status.  Either way the
   buffer is no longer this connection's. */
static const char *kn_take(ws_conn_t *c, int *status)
{
   const char *why = chainboot_refusal();

   *status = 503;
   if (why == NULL && !chainboot_image_ok(c->kn_buf, c->kn_len)) {
      *status = 422;
      why = "That is not a Pi1MHz kernel image - the Pi carries on as it was.";
   }
   if (why != NULL) {
      kn_discard(c);
      return why;
   }
   bool taken = chainboot_request(c->kn_buf, c->kn_len, c->kn_cap);
   c->kn_buf = NULL;                  /* chainboot's now, or freed by it */
   kn_discard(c);                     /* ... so this only clears len/cap */
   if (!taken) {
      *status = 507;
      return "There is no room for kernel.now.";
   }
   return NULL;
}

static const char *kn_status_text(int status)
{
   return status == 413 ? "Payload Too Large"
        : status == 422 ? "Unprocessable Content"
        : status == 507 ? "Insufficient Storage"
        :                 "Service Unavailable";
}

static bool upload_fail_status(ws_conn_t *c, int status, const char *stext,
                               const char *msg)
{
   ws_strbuf_t b;

   if (c->up_file_open) {
      f_close(&c->write_file.up);
      c->up_file_open = false;
   }
   upload_discard_temp(c);       /* leave any pre-existing target intact */
   kn_discard(c);                /* a failed kernel.now: free its 4 MB now */
   c->up_state = UP_FAILED;

   sb_init(&b);
   page_open(&b, "Upload failed");
   sb_puts(&b, "<h1>Upload failed</h1><div class=\"card\">"
               "<p class=\"err\">");
   sb_html(&b, msg);
   sb_puts(&b, "</p><p><a href=\"");
   append_files_url(&b, c->up_dir);
   sb_puts(&b, "\">Back to folder</a></p></div>");
   page_close(&b);
   return ws_finish_html(c, status, stext, &b);
}

static bool upload_fail(ws_conn_t *c, const char *msg)
{
   return upload_fail_status(c, 400, "Bad Request", msg);
}

/* A refused kernel.now: the status kn_begin / kn_take chose, as the WebDAV
   PUT path sends it, so a script can tell "too big" from "not a kernel". */
static bool upload_fail_kn(ws_conn_t *c, int status, const char *why)
{
   return upload_fail_status(c, status, kn_status_text(status), why);
}

static bool upload_flush(ws_conn_t *c);

static bool upload_write(ws_conn_t *c, const uint8_t *data, size_t len)
{
   if (c->kn_buf != NULL && len != 0u) {
      if (!kn_append(c, data, len))
         return upload_fail_kn(c, 413, "kernel.now is larger than 4 MB.");
      c->up_bytes_written += (uint32_t)len;
      return true;
   }

   if (len == 0u || !c->up_file_open)
      return true;

   /* The Beeb started the drive whose image we are replacing.  We have only
      written the .part temp - the live image is untouched - so just drop the
      temp and stop (upload_fail closes the file and discards it).  An early
      out; the completion re-check would refuse the rename anyway. */
   if (c->up_lun_p1 != 0u
       && filesystemReadLunStatus((uint8_t)(c->up_lun_p1 - 1u))) {
      c->up_buf_len = 0u;            /* staged bytes die with the upload */
      return upload_fail(c, "The Beeb started that drive mid-upload, so the "
                            "upload was cancelled - the existing image is "
                            "unchanged. Type *BYE and upload again.");
   }

   /* Stage into dl_buf and write a whole chunk at a time.  Handing each
      scanned segment straight to f_write made FatFs issue a CMD25 burst of a
      couple of kilobytes, and the card then paid a STOP plus a full
      programming wait for each - measured at 0.19 MB/s for a 20 MB upload,
      the slowest of the three write paths, against 1.6 MB/s for WebDAV which
      already buffered. */
   while (len > 0u && c->up_state == UP_DATA) {
      size_t space = WS_FILE_CHUNK - c->up_buf_len;
      size_t n     = (len < space) ? len : space;

      memcpy(c->dl_buf + c->up_buf_len, data, n);
      c->up_buf_len += n;
      data += n;
      len  -= n;
      if (c->up_buf_len == WS_FILE_CHUNK && !upload_flush(c))
         return false;
   }
   return true;
}

/* Push staged upload bytes to the card.  On failure the error response is
   queued by upload_fail and false propagates to stop the body being fed. */
static bool upload_flush(ws_conn_t *c)
{
   UINT bw = 0u;
   size_t len = c->up_buf_len;

   if (len == 0u)
      return true;
   c->up_buf_len = 0u;
   if (f_write(&c->write_file.up, c->dl_buf, (UINT)len, &bw) != FR_OK || bw != len) {
      /* Returns "connection still alive", not "the write worked" - which is
         what every caller up the chain means by false, all the way to
         ws_recv, where false becomes ERR_ABRT and tells lwIP the pcb has
         already been freed.  upload_fail() queues the error page and leaves
         the connection up precisely so it can be sent, so its value is the
         one to pass on; it only returns false if queuing the page itself ran
         out of memory and tore the connection down.
         What stops the body being fed is up_state going to UP_FAILED, which
         upload_fail sets - see the loop guards below and in
         upload_feed_data. */
      return upload_fail(c, "Writing to the SD card failed "
                            "(the card may be full or write-protected).");
   }
   c->up_bytes_written += (uint32_t)len;
   return true;
}

static bool upload_finish(ws_conn_t *c)
{
   ws_strbuf_t b;

   if (c->kn_buf != NULL) {
      int         status;
      const char *why = kn_take(c, &status);
      if (why != NULL)
         return upload_fail_kn(c, status, why);
      c->up_complete = true;
      c->up_state = UP_EPILOGUE;
      sb_init(&b);
      page_open(&b, "Restarting");
      sb_printf(&b, "<h1>Restarting</h1><div class=\"card\"><p>kernel.now "
                    "(%lu bytes) was received - the Pi is restarting into it. "
                    "It is not saved on the card: a power cycle goes back to "
                    "the card's kernel.</p></div>",
                (unsigned long)c->up_bytes_written);
      page_close(&b);
      return ws_finish_html(c, 200, "OK", &b);
   }

   if (c->up_file_open) {
      FRESULT fr;

      if (!upload_flush(c))          /* trailing partial chunk */
         return false;
      fr = f_close(&c->write_file.up);
      c->up_file_open = false;
      if (fr != FR_OK)
         return upload_fail(c, "The file could not be saved correctly.");
   }

   /* Promote the completed .part to the real name.  Re-check busy first: the
      body streamed for seconds and the Beeb can have opened the target in
      that window, so trust a check here rather than the one at begin (same
      reasoning as the WebDAV PUT finalise).  On any failure upload_fail drops
      the temp, leaving a pre-existing target intact.  The unlink-then-rename
      has the same small window the DAV path documents: f_rename within one
      FAT directory does not allocate, so a failure after the unlink is
      extremely unlikely. */
   if (c->up_temp_exists) {
      char full[WS_UP_FULL_MAX];
      char tmp[WS_UP_TMP_MAX];

      FILINFO old_fno;
      bool    had_date;

      upload_build_paths(c, full, sizeof full, tmp, sizeof tmp);
      if (beeb_path_busy(full))
         return upload_fail(c, WS_BUSY_MSG);
      /* Capture the existing target's date before it goes, same as
         dav_put_finish: the freshly written temp carries only the
         FF_FS_NORTC default, so a replace would otherwise reset the file's
         date to 2026-02-04.  A browser multipart POST does not send the
         source file's mtime, so the old date is the best available. */
      had_date = (f_stat(full, &old_fno) == FR_OK);
      if (had_date && (old_fno.fattrib & AM_DIR) != 0u)
         return upload_fail_status(c, 409, "Conflict", WS_UP_DIR_MSG);
      (void)f_unlink(full);                 /* f_rename needs a free target */
      if (f_rename(tmp, full) != FR_OK) {
         /* Target already unlinked and the rename failed, so the ".part" temp
            is now the only copy of the uploaded data - keep it rather than
            discard both (clear the flag so the abort cleanup leaves it on the
            card).  This window is tiny: an f_rename within one FAT directory
            does not allocate, so it essentially only fails on media error. */
         c->up_temp_exists = false;
         ws_fs_mutated();
         return upload_fail(c, "The file could not be saved; the uploaded data "
                               "was kept as a \".part\" file on the card.");
      }
      c->up_temp_exists = false;
      ws_fs_mutated();                       /* the directory really changed */
      if (had_date) {
         FILINFO keep;
         keep.fdate = old_fno.fdate;
         keep.ftime = old_fno.ftime;
         (void)f_utime(full, &keep);         /* best-effort */
      }
      /* Nudge a connected MTP host, as every other mutation route in this
         file does (PUT, DELETE, MKCOL, COPY, MOVE).  Without it the browser
         upload is the one path after which MTP keeps serving the stale
         object. */
      if (had_date)
         mtp_fs_notify_object_changed(full);
      else
         mtp_fs_notify_object_added(full);
   }

   c->up_complete = true;
   c->up_state = UP_EPILOGUE;

   sb_init(&b);
   page_open(&b, "Upload complete");
   sb_puts(&b, "<h1>Upload complete</h1><div class=\"card\"><p><code>");
   sb_html(&b, c->up_name);
   sb_printf(&b, "</code> (%lu bytes) was saved.</p><p><a href=\"",
             (unsigned long)c->up_bytes_written);
   append_files_url(&b, c->up_dir);
   sb_puts(&b, "\">Back to folder</a></p></div>");
   page_close(&b);
   return ws_finish_html(c, 200, "OK", &b);
}

/* Parse the multipart part header in up_head[] and open the target file. */
static bool upload_begin_part(ws_conn_t *c)
{
   char        fname[FF_LFN_BUF + 1];
   const char *base;
   const char *s;
   /* Big enough for up_dir (up to WS_PATH_MAX-1) + '/' + base (up to
      FF_LFN_BUF) + NUL, so the snprintf below can never truncate. */
   char        full[WS_UP_FULL_MAX];

   if (!ws_extract_filename(c->up_head, fname, sizeof fname)
       || fname[0] == '\0')
      return upload_fail(c, "No file was selected for upload.");

   base = ws_basename(fname);
   if (base[0] == '\0'
       || strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
      return upload_fail(c, "The uploaded file has an invalid name.");
   for (s = base; *s != '\0'; ++s) {
      if ((unsigned char)*s < 0x20u)
         return upload_fail(c, "The uploaded file has an invalid name.");
   }

   /* Record the name now so upload_build_paths (and upload_discard_temp on
      any abort) rebuild the target and its .part temp consistently - in the
      form FatFs will store it, so "elite.ssd." meets the busy check as
      "elite.ssd" (see ws_normalize_path). */
   snprintf(c->up_name, sizeof c->up_name, "%.*s",
            (int)ws_fat_name_len(base, strlen(base)), base);

   {
      char tmp[WS_UP_TMP_MAX];
      upload_build_paths(c, full, sizeof full, tmp, sizeof tmp);
      /* The folder was resolved by route_upload; an 8.3 alias for the name
         itself is recorded as its long name, once, so the busy checks here
         and at completion - and the .part temp - all use the real one. */
      if (!ws_resolve_aliases(full, sizeof full))
         return upload_fail(c, "The uploaded file has an invalid name.");
      strlcpy(c->up_name, ws_basename(full), sizeof c->up_name);
      upload_build_paths(c, full, sizeof full, tmp, sizeof tmp);
      if (ws_private_path(full, false))
         return upload_fail(c, "config_private: Pi1MHz.cfg cannot be replaced from here.");

      /* kernel.now in the root is not saved: the Pi restarts into it. */
      if (ws_is_kernel_now(full)) {
         int         status;
         const char *why = kn_begin(c, 0u, &status);
         if (why != NULL)
            return upload_fail_kn(c, status, why);
         c->up_bytes_written = 0u;
         c->up_buf_len = 0u;
         return true;
      }

      /* The browser upload form is a third way onto the card, alongside MTP
         and the DAV verbs.  Like WebDAV PUT it streams into a "<name>.part"
         temp and only replaces the real target at completion, after a
         re-check - so a disconnect, or the Beeb opening the file mid-upload,
         cannot destroy a pre-existing file.  Still refuse up front if the
         Beeb already holds it open. */
      if (beeb_path_busy(full))
         return upload_fail(c, WS_BUSY_MSG);

      /* As WebDAV PUT refuses: the completion's f_unlink would delete an
         empty folder of this name, and the rename then put the file in
         its place.  Re-checked there, as the folder can appear meanwhile. */
      {
         FILINFO fno;
         if (f_stat(full, &fno) == FR_OK && (fno.fattrib & AM_DIR) != 0u)
            return upload_fail_status(c, 409, "Conflict", WS_UP_DIR_MSG);
      }

      if (f_open(&c->write_file.up, tmp, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
         return upload_fail(c, "The file could not be created on the SD card.");
      c->up_temp_exists = true;
   }

   /* Remembered so upload_write() can spot the Beeb starting this LUN part
      way through - now only an early-out, since the completion re-check is
      the real guard and the live image is never touched until the rename. */
   {
      int8_t upLun = filesystemLunFromHostPath(full);
      c->up_lun_p1 = (upLun >= 0) ? (uint8_t)(upLun + 1) : 0u;
   }

   c->up_file_open = true;
   c->up_bytes_written = 0u;
   c->up_buf_len = 0u;
   return true;
}

/* Stream multipart body bytes to the SD card, holding back the bytes
   that could still turn out to be the closing boundary. */
static bool upload_feed_data(ws_conn_t *c, const uint8_t *data, size_t len)
{
   size_t delim = c->up_delim_len;
   size_t hold  = (delim > 0u) ? delim - 1u : 0u;

   while (len > 0u && c->up_state == UP_DATA) {
      uint8_t work[WS_UPLOAD_WORK];
      size_t  maxslice = WS_UPLOAD_WORK - c->up_tail_len;
      size_t  slice = (len < maxslice) ? len : maxslice;
      size_t  work_len;
      int     found;

      memcpy(work, c->up_tail, c->up_tail_len);
      memcpy(work + c->up_tail_len, data, slice);
      work_len = c->up_tail_len + slice;
      data += slice;
      len  -= slice;

      found = ws_memfind(work, work_len,
                         (const uint8_t *)c->up_delim, delim);
      if (found >= 0) {
         /* Distinguish the closing boundary ("\r\n--<boundary>--\r\n",
            ends the form) from an intermediate boundary
            ("\r\n--<boundary>\r\n", introduces another part).  The
            two bytes that follow the matched delimiter tell us which.
            We may have to look in both the working slice and the
            still-unread caller buffer; if neither has 2 bytes yet,
            stash the remainder back in up_tail and ask for more.
            Without this check, an intermediate boundary causes the
            first part to be saved and every subsequent part to be
            silently dropped on the floor - a tedious failure mode for
            anyone curl'ing multiple -F file uploads. */
         size_t after_off = (size_t)found + delim;
         uint8_t peek[2] = {0u, 0u};
         size_t  peek_have = 0u;
         if (after_off < work_len) {
            size_t take = work_len - after_off;
            if (take > 2u) take = 2u;
            memcpy(peek, work + after_off, take);
            peek_have += take;
         }
         if (peek_have < 2u && len > 0u) {
            size_t take = 2u - peek_have;
            if (take > len) take = len;
            memcpy(peek + peek_have, data, take);
            peek_have += take;
         }
         if (peek_have < 2u) {
            /* Not enough bytes to decide yet - keep the matched
               delimiter in up_tail and wait for the next callback. */
            if (!upload_write(c, work, (size_t)found))
               return false;
            if (c->up_state != UP_DATA)
               return true;
            /* peek[] may include bytes taken from the caller buffer that
               were never copied into work[], so stash it explicitly. */
            c->up_tail_len = delim + peek_have;
            memmove(c->up_tail, work + found, delim);
            memcpy(c->up_tail + delim, peek, peek_have);
            return true;
         }
         if (peek[0] != '-' || peek[1] != '-') {
            /* Intermediate boundary: another part follows.  We only
               support single-file uploads from the built-in form, so
               reject explicitly rather than silently dropping the rest.
               upload_fail closes the file and discards the ".part" temp, so
               the partial multi-part write is thrown away and any pre-existing
               target is left intact - there is no point flushing the staged
               tail into a temp we are about to unlink. */
            return upload_fail(c,
                "Multi-file uploads are not supported; please submit "
                "one file per upload.");
         }
         /* Closing boundary - finalise the first (and only) part. */
         if (!upload_write(c, work, (size_t)found))
            return false;
         if (c->up_state != UP_DATA)
            return true;          /* a write error was reported */
         c->up_tail_len = 0u;
         return upload_finish(c);
      } else {
         size_t writeable = (work_len > hold) ? (work_len - hold) : 0u;
         if (writeable > 0u) {
            if (!upload_write(c, work, writeable))
               return false;
            if (c->up_state != UP_DATA)
               return true;
         }
         c->up_tail_len = work_len - writeable;
         memmove(c->up_tail, work + writeable, c->up_tail_len);
      }
   }
   return true;
}

static bool upload_consume(ws_conn_t *c, const uint8_t *data, size_t len)
{
   size_t pos = 0u;

   while (pos < len) {
      if (c->up_state == UP_PART_HEADER) {
         size_t space = WS_UPLOAD_HEAD_MAX - c->up_head_len;
         size_t take  = len - pos;
         int    body_at;

         if (take > space)
            take = space;
         memcpy(c->up_head + c->up_head_len, data + pos, take);
         c->up_head_len += take;
         pos += take;
         c->up_head[c->up_head_len] = '\0';

         body_at = ws_find_header_end(c->up_head, c->up_head_len);
         if (body_at >= 0) {
            if (!upload_begin_part(c))
               return false;
            if (c->up_state == UP_FAILED)
               return true;       /* failure page already queued */
            c->up_state = UP_DATA;
            c->up_tail_len = 0u;
            if (!upload_feed_data(c,
                                  (const uint8_t *)c->up_head + body_at,
                                  c->up_head_len - (size_t)body_at))
               return false;
         } else if (c->up_head_len >= WS_UPLOAD_HEAD_MAX) {
            return upload_fail(c, "The upload form data is malformed.");
         } else {
            return true;          /* need more data */
         }
      } else if (c->up_state == UP_DATA) {
         if (!upload_feed_data(c, data + pos, len - pos))
            return false;
         pos = len;
      } else {
         /* UP_EPILOGUE / UP_FAILED: discard the rest */
         pos = len;
      }
   }
   return true;
}

static bool route_upload(ws_conn_t *c, const char *rawpath, int body_at)
{
   char    decoded[WS_PATH_MAX];
   char    dir[WS_PATH_MAX];
   char    ctype[256];
   char    boundary[WS_BOUNDARY_MAX];
   FILINFO fno;

   if (!text_url_decode(rawpath + 6, decoded, sizeof decoded))   /* skip "/files" */
      return ws_error(c, 400, "Bad Request",
                      "That path is too long.");
   ws_normalize_path(decoded, dir, sizeof dir);
   if (!ws_path_is_safe(dir) || !ws_resolve_aliases(dir, sizeof dir))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");

   if (!ws_is_root(dir)) {
      if (f_stat(dir, &fno) != FR_OK || (fno.fattrib & AM_DIR) == 0u)
         return ws_error(c, 404, "Not Found",
                         "The upload folder does not exist.");
   }

   if (!ws_find_header(c->reqhdr, (size_t)body_at, "Content-Type",
                       ctype, sizeof ctype)
       || !ws_prefix_ci_str(ctype, "multipart/form-data"))
      return ws_error(c, 400, "Bad Request",
                      "Uploads must use multipart/form-data.");
   if (!ws_extract_boundary(ctype, boundary, sizeof boundary))
      return ws_error(c, 400, "Bad Request",
                      "The upload is missing its multipart boundary.");

   strlcpy(c->up_dir, dir, sizeof c->up_dir);
   c->up_delim[0] = '\r';
   c->up_delim[1] = '\n';
   c->up_delim[2] = '-';
   c->up_delim[3] = '-';
   strlcpy(c->up_delim + 4, boundary, sizeof c->up_delim - 4u);
   c->up_delim_len = 4u + strlen(boundary);

   c->state = CONN_RECV_UPLOAD;
   c->up_state = UP_PART_HEADER;
   c->up_head_len = 0u;
   c->up_tail_len = 0u;
   c->up_complete = false;
   c->up_bytes_written = 0u;

   return upload_consume(c, (const uint8_t *)c->reqhdr + body_at,
                         c->reqhdr_len - (size_t)body_at);
}

/* ------------------------------------------------------------------ */
/* WebDAV (RFC 4918, class-1 + LOCK stubs)                             */
/* ------------------------------------------------------------------ */

/* Convert the URL path coming in on a WebDAV request to an absolute
   SD-card path.  Empty / "/" / unspecified becomes "/".  Returns
   false if the URL didn't fit in the decode buffer (caller should
   surface a 400 - the path is too long to handle, NOT a missing
   resource), or if the path-safety check rejects it (control chars,
   ".."), or if resolving an 8.3 alias made it too long. */
static bool dav_url_to_sdpath(const char *rawpath, char *sdpath,
                              size_t sdpath_sz)
{
   char decoded[WS_PATH_MAX];

   if (!text_url_decode(rawpath, decoded, sizeof decoded))
      return false;
   ws_normalize_path(decoded, sdpath, sdpath_sz);
   return ws_path_is_safe(sdpath) && ws_resolve_aliases(sdpath, sdpath_sz);
}

/* Day-of-week from a Gregorian Y/M/D via Zeller's congruence.  Used
   to fill in the day-name field of the IMF-fixdate header below; some
   strict client toolchains (RFC 7231 parsers in Java HttpClient and a
   few macOS libraries) reject the header if the weekday does not
   match the date.  Returns 0..6 = Sun..Sat. */
static unsigned int ws_day_of_week(unsigned int year, unsigned int month,
                                   unsigned int day)
{
   unsigned int y = year;
   unsigned int m = month;
   unsigned int K, J;
   /* Zeller treats Jan/Feb as months 13/14 of the previous year. */
   if (m < 3u) { m += 12u; y -= 1u; }
   K = y % 100u;
   J = y / 100u;
   /* h = 0 Saturday, 1 Sunday, ..., 6 Friday */
   {
      unsigned int h = (day + (13u * (m + 1u)) / 5u
                        + K + K/4u + J/4u + 5u*J) % 7u;
      /* Re-map to 0..6 = Sun..Sat (what our days[] table expects). */
      return (h + 6u) % 7u;
   }
}

/* HTTP-date (RFC 7231 IMF-fixdate) for a FatFs FILINFO timestamp.
   FatFs stores date/time in DOS format:
     fdate: bits 15..9 = year - 1980, bits 8..5 = month (1-12),
            bits 4..0  = day (1-31)
     ftime: bits 15..11 = hour, bits 10..5 = minute,
            bits 4..0  = sec/2
   Decode that into "DDD, DD Mon YYYY HH:MM:SS GMT".  The weekday is
   computed via Zeller's congruence so strict clients that re-parse
   the header (RFC 7231 forbids mismatching weekday/date) accept it.

   If fdate is 0 (file created by code that didn't set a timestamp -
   FatFs returns this when there is no RTC and no explicit time set
   via f_utime / FATFS_TIMER hook), fall back to the firmware build
   date so the entry shows SOMETHING reasonable rather than the DOS
   epoch (Jan 1 1980). */
/* Decode the compiler's build date from __DATE__ ("Mmm DD YYYY", day
   space-padded for 1-9) at compile time, so the build-date fallbacks below
   do not parse a string constant at runtime.  Day and year are branchless
   arithmetic; month maps the 3-letter prefix (3rd letter is unique except
   'n' = Jan/Jun and 'r' = Mar/Apr, split by the 2nd / 1st letter). */
#define WS_BUILD_DAY   ((unsigned)((((__DATE__[4] >> 4) & 1) * (__DATE__[4] & 0x0F)) * 10 \
                                   + (__DATE__[5] - '0')))
#define WS_BUILD_YEAR  ((unsigned)((__DATE__[7]-'0')*1000 + (__DATE__[8]-'0')*100 \
                                   + (__DATE__[9]-'0')*10 + (__DATE__[10]-'0')))
#define WS_BUILD_MONTH ((unsigned)( \
     __DATE__[2]=='n' ? (__DATE__[1]=='a' ? 1 : 6)  \
   : __DATE__[2]=='b' ? 2                            \
   : __DATE__[2]=='r' ? (__DATE__[0]=='M' ? 3 : 4)  \
   : __DATE__[2]=='y' ? 5  : __DATE__[2]=='l' ? 7   \
   : __DATE__[2]=='g' ? 8  : __DATE__[2]=='p' ? 9   \
   : __DATE__[2]=='t' ? 10 : __DATE__[2]=='v' ? 11 : 12))

/* Shift a FAT-packed (fdate,ftime) pair by `minutes` (may be negative),
   rolling across day/month/year boundaries, and clamp into FAT's
   representable range (1980..2107).  Used to translate between the
   timezone-naive local time held in the SD directory entry and the GMT
   that Windows' WebDAV client sends/expects (the device has no RTC or
   timezone of its own - see webdav_utc_offset_minutes).  A zero offset,
   or fdate == 0 (no timestamp / build-date fallback), is left untouched.
   Uses Howard Hinnant's days<->civil algorithms for the date math. */
static void fat_shift_minutes(uint16_t *fdate, uint16_t *ftime, int minutes)
{
   int  year, month, day, hh, mm, ss2;
   long y, era, yoe, doy, doe, days, total, ndays, minofday;
   long z, era2, doe2, yoe2, y2, doy2, mp;

   if (minutes == 0 || *fdate == 0u)
      return;

   year  = 1980 + (int)(((unsigned)*fdate >> 9) & 0x7Fu);
   month = (int)(((unsigned)*fdate >> 5) & 0x0Fu);
   day   = (int)((unsigned)*fdate        & 0x1Fu);
   hh    = (int)(((unsigned)*ftime >> 11) & 0x1Fu);
   mm    = (int)(((unsigned)*ftime >> 5)  & 0x3Fu);
   ss2   = (int)((unsigned)*ftime        & 0x1Fu);   /* seconds / 2 */

   if (month < 1) month = 1;
   if (day   < 1) day   = 1;

   /* days since 1970-01-01 */
   y   = year - (month <= 2 ? 1 : 0);
   era = (y >= 0 ? y : y - 399) / 400;
   yoe = y - era * 400;
   doy = (153L * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
   doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
   days = era * 146097L + doe - 719468L;

   total    = days * 1440L + (long)hh * 60L + (long)mm + (long)minutes;
   ndays    = total / 1440L;
   minofday = total - ndays * 1440L;
   if (minofday < 0) { minofday += 1440L; ndays -= 1; }

   hh = (int)(minofday / 60L);
   mm = (int)(minofday % 60L);

   /* civil date from day count */
   z    = ndays + 719468L;
   era2 = (z >= 0 ? z : z - 146096) / 146097;
   doe2 = z - era2 * 146097L;
   yoe2 = (doe2 - doe2 / 1460L + doe2 / 36524L - doe2 / 146096L) / 365L;
   y2   = yoe2 + era2 * 400L;
   doy2 = doe2 - (365L * yoe2 + yoe2 / 4L - yoe2 / 100L);
   mp   = (5L * doy2 + 2L) / 153L;
   day   = (int)(doy2 - (153L * mp + 2L) / 5L + 1L);
   month = (int)(mp + (mp < 10 ? 3 : -9));
   year  = (int)(y2 + (month <= 2 ? 1 : 0));

   if (year < 1980) {
      year = 1980; month = 1; day = 1; hh = 0; mm = 0; ss2 = 0;
   } else if (year > 2107) {
      year = 2107; month = 12; day = 31; hh = 23; mm = 59; ss2 = 29;
   }

   *fdate = (uint16_t)(((unsigned)(year - 1980) << 9)
                       | ((unsigned)month << 5) | (unsigned)day);
   *ftime = (uint16_t)(((unsigned)hh << 11)
                       | ((unsigned)mm << 5) | (unsigned)ss2);
}

/* Minutes east of UTC configured for this device (0 when unset). */
static int ws_utc_offset_minutes(void)
{
   const wifi_config_t *cfg = wifi_get_config();
   return (cfg != NULL) ? (int)cfg->webdav_utc_offset_minutes : 0;
}

/* Decode a FAT (fdate, ftime) pair into calendar fields.  False when fdate
   is 0 (no timestamp) or the month is out of range - both formatters below
   then fall back to the build date. */
static bool dav_decode_fat_datetime(uint16_t fdate, uint16_t ftime,
                                    unsigned int *year, unsigned int *month,
                                    unsigned int *day, unsigned int *hour,
                                    unsigned int *minute, unsigned int *second)
{
   if (fdate == 0u)
      return false;
   *year   = ((unsigned int)fdate >> 9)  + 1980u;
   *month  = ((unsigned int)fdate >> 5)  & 0x0Fu;
   *day    = (unsigned int)fdate         & 0x1Fu;
   *hour   = ((unsigned int)ftime >> 11) & 0x1Fu;
   *minute = ((unsigned int)ftime >> 5)  & 0x3Fu;
   *second = ((unsigned int)ftime & 0x1Fu) * 2u;
   return *month >= 1u && *month <= 12u;
}

static void dav_format_date(char *out, size_t out_sz,
                            uint16_t fdate, uint16_t ftime)
{
   static const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
   static const char *days   = "SunMonTueWedThuFriSat";
   unsigned int year, month, day, hour, minute, second;

   if (dav_decode_fat_datetime(fdate, ftime, &year, &month, &day, &hour, &minute, &second)) {
      {
         unsigned int dow = ws_day_of_week(year, month, day);
         snprintf(out, out_sz,
                  "%.3s, %02u %.3s %04u %02u:%02u:%02u GMT",
                  &days[dow * 3u], day,
                  &months[(month - 1u) * 3u], year,
                  hour, minute, second);
         return;
      }
      /* Malformed fdate - fall through to the build-date fallback. */
   }

   {
      /* Build-date fallback: the compiler's __DATE__ is decoded at compile
         time via the WS_BUILD_* macros above; __TIME__ is "HH:MM:SS". */
      const char  *bt = __TIME__;
      unsigned int mi;
      day  = WS_BUILD_DAY;
      mi   = WS_BUILD_MONTH - 1u;   /* 0-based index into months[] */
      year = WS_BUILD_YEAR;
      unsigned int dow  = ws_day_of_week(year, mi + 1u, day);

      snprintf(out, out_sz,
               "%.3s, %02u %.3s %04u %c%c:%c%c:%c%c GMT",
               &days[dow * 3u], day, &months[mi * 3u], year,
               bt[0], bt[1], bt[3], bt[4], bt[6], bt[7]);
   }
}

/* ISO-8601 (RFC 3339) creation-date for the WebDAV <D:creationdate>
   element.  Same DOS-fields decode as dav_format_date, just emitted
   in YYYY-MM-DDTHH:MM:SSZ format.  Build-date fallback when fdate
   is 0. */
static void dav_format_creationdate(char *out, size_t out_sz,
                                    uint16_t fdate, uint16_t ftime)
{
   unsigned int year, month, day, hour, minute, second;
   if (dav_decode_fat_datetime(fdate, ftime, &year, &month, &day, &hour, &minute, &second)) {
      {
         snprintf(out, out_sz, "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  year, month, day, hour, minute, second);
         return;
      }
   }
   /* Build-date fallback - emit __DATE__/__TIME__ in ISO format, decoded
      at compile time via the shared WS_BUILD_* macros (see above). */
   {
      /* Build-date fallback: __DATE__/__TIME__ decoded at compile time via
         the shared WS_BUILD_* macros above. */
      const char  *bt = __TIME__;
      day   = WS_BUILD_DAY;
      month = WS_BUILD_MONTH;
      year  = WS_BUILD_YEAR;

      snprintf(out, out_sz, "%04u-%02u-%02uT%c%c:%c%c:%c%cZ",
               year, month, day,
               bt[0], bt[1], bt[3], bt[4], bt[6], bt[7]);
   }
}

/* Emit one PROPFIND <D:response> element for an SD entry.  url_path
   must already be URL-encoded; is_dir controls the resourcetype.
   size is ignored for directories.  fdate/ftime are the DOS-format
   timestamp fields from the FatFs FILINFO; zero values fall back to
   the firmware build date in the formatting helpers. */
static void dav_emit_response(ws_strbuf_t *b, const char *url_path,
                              bool is_dir, uint32_t size,
                              const char *display_name,
                              uint16_t fdate, uint16_t ftime)
{
   char modified[40];
   char created[32];

   /* The FAT entry holds local time; getlastmodified/creationdate are GMT.
      Convert local -> GMT by shifting back by the configured offset. */
   fat_shift_minutes(&fdate, &ftime, -ws_utc_offset_minutes());

   dav_format_date(modified, sizeof modified, fdate, ftime);
   dav_format_creationdate(created, sizeof created, fdate, ftime);

   sb_puts(b, "<D:response><D:href>");
   sb_html(b, url_path);    /* url_path is already %-encoded; sb_html escapes XML */
   sb_puts(b, "</D:href><D:propstat><D:prop>"
              "<D:displayname>");
   sb_html(b, display_name);
   sb_puts(b, "</D:displayname>"
              "<D:getlastmodified>");
   sb_puts(b, modified);
   sb_puts(b, "</D:getlastmodified>"
              "<D:creationdate>");
   sb_puts(b, created);
   sb_puts(b, "</D:creationdate>"
              "<D:resourcetype>");
   if (is_dir)
      sb_puts(b, "<D:collection/>");
   sb_puts(b, "</D:resourcetype>");
   if (!is_dir) {
      sb_printf(b, "<D:getcontentlength>%lu</D:getcontentlength>"
                   "<D:getcontenttype>application/octet-stream</D:getcontenttype>",
                (unsigned long)size);
   } else if (ws_sd_free_request()) {
      /* RFC 4331: quota-available-bytes is free space, quota-used-bytes
         is currently consumed.  Windows Explorer reads these from the
         response for the share's root (and sometimes any directory) to
         show "X free of Y" in the address bar - without them it shows
         a fabricated default (the user's 86.8 GB / 929 GB report).
         Emit them only when the cached numbers are valid; with no
         cache yet, omitting the properties returns the same client
         behaviour as before.

         The values are uint64_t (a 32 GB card needs > 32 bits) but the
         bare-metal printf has no %llu support.  Format the digits by
         hand into a 24-byte buffer and emit via %s. */
      char     dec_free[24];
      char     dec_used[24];
      uint64_t used = (g_ws_sd_total_bytes > g_ws_sd_free_bytes)
                    ? (g_ws_sd_total_bytes - g_ws_sd_free_bytes) : 0u;
      ws_format_u64(dec_free, sizeof dec_free, g_ws_sd_free_bytes);
      ws_format_u64(dec_used, sizeof dec_used, used);
      sb_printf(b,
                "<D:quota-available-bytes>%s</D:quota-available-bytes>"
                "<D:quota-used-bytes>%s</D:quota-used-bytes>",
                dec_free, dec_used);
   }
   sb_puts(b, "<D:supportedlock>"
              "<D:lockentry><D:lockscope><D:exclusive/></D:lockscope>"
              "<D:locktype><D:write/></D:locktype></D:lockentry>"
              "</D:supportedlock>"
              "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
              "</D:response>");
}

/* Build the "/dav-encoded" form of an SD path: every segment %-encoded
   except '/' itself.  Used for the <D:href> field.  trailing_slash
   appends '/' for non-root paths; the root path is already "/" and
   needs no further suffix. */
static void dav_append_url_path(ws_strbuf_t *b, const char *sdpath,
                                bool trailing_slash)
{
   sb_urlpath(b, sdpath);
   if (trailing_slash && (sdpath[0] != '/' || sdpath[1] != '\0'))
      sb_putc(b, '/');
}

static bool route_dav_options(ws_conn_t *c)
{
   ws_strbuf_t r;

   sb_init(&r);
   sb_printf(&r,
      "HTTP/1.1 200 OK\r\n"
      "DAV: 1, 2\r\n"
      "MS-Author-Via: DAV\r\n"
      "Allow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, COPY, MOVE, "
      "PROPFIND, PROPPATCH, LOCK, UNLOCK, POST\r\n"
      "Content-Length: 0\r\n"
      "%s"
      "\r\n", ws_connection_hdr(c));

   return ws_install_response(c, &r, CONN_SEND_MEM);
}

static bool route_dav_propfind(ws_conn_t *c, const char *rawpath, int body_at)
{
   char        sdpath[WS_PATH_MAX];
   char        depth_hdr[16];
   FILINFO     fno;
   ws_strbuf_t b;
   int         depth = 1;
   (void)body_at;   /* PROPFIND body lists requested props; we return them all */

   if (!dav_url_to_sdpath(rawpath, sdpath, sizeof sdpath))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");

   if (ws_find_header(c->reqhdr, c->reqhdr_len, "Depth",
                      depth_hdr, sizeof depth_hdr)) {
      /* Depth: 0 -> self only; 1 -> self + immediate children;
         "infinity" -> reject explicitly per RFC 4918 §9.1 so the
         client knows the listing it gets back is bounded and is not
         a complete tree.  Silently capping at 1 (the original
         behaviour) made deep clients believe the truncated listing
         was the whole story.  Anything else -> treat as 1. */
      if (ws_prefix_ci_str(depth_hdr, "infinity"))
         return ws_error(c, 403, "Forbidden",
                         "PROPFIND with Depth: infinity is not "
                         "supported; use Depth: 0 or 1.");
      depth = (strcmp(depth_hdr, "0") == 0) ? 0 : 1;
   }

   bool is_root = ws_is_root(sdpath);
   bool is_dir;
   if (is_root) {
      is_dir = true;
   } else {
      /* Cache hit avoids f_stat against the cold FATFS window.  For
         Windows Explorer's per-child PROPFIND fanout (one PROPFIND
         per directory entry after the parent walk) this is the hot
         path - the parent walk populated the cache, every child
         lookup is then memory-only. */
      if (!ws_propfind_cache_lookup(sdpath, &fno)) {
         if (f_stat(sdpath, &fno) != FR_OK)
            return ws_error(c, 404, "Not Found", "No such resource.");
      }
      is_dir = (fno.fattrib & AM_DIR) != 0u;
   }

   sb_init(&b);
   sb_puts(&b,
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<D:multistatus xmlns:D=\"DAV:\">");

   /* Self */
   {
      ws_strbuf_t url;
      sb_init(&url);
      dav_append_url_path(&url, sdpath, is_dir);
      if (url.data == NULL) {
         sb_free(&b);
         return ws_oom(c);
      }
      dav_emit_response(&b, url.data, is_dir,
                        is_root ? 0u : (uint32_t)fno.fsize,
                        is_root ? "/" : ws_basename(sdpath),
                        /* root has no stat info - pass 0 fdate so
                           dav_format_date falls back to build date */
                        is_root ? 0u : fno.fdate,
                        is_root ? 0u : fno.ftime);
      sb_free(&url);
   }

   /* Children at depth 1 */
   if (depth == 1 && is_dir) {
      DIR     dir;
      FILINFO chld;
      /* Start a fresh PROPFIND cache generation.  We populate it as
         we walk the children below; the next per-child Depth:0
         PROPFIND will hit this cache and skip its own f_stat. */
      ws_propfind_cache_begin();
      if (f_opendir(&dir, sdpath) == FR_OK) {
         FRESULT      rfr;
         unsigned int nchild = 0u;
         while ((rfr = f_readdir(&dir, &chld)) == FR_OK && chld.fname[0] != '\0') {
            ws_strbuf_t url;
            bool        child_is_dir = (chld.fattrib & AM_DIR) != 0u;

            if (ws_private_child(sdpath, chld.fname))
               continue;

            /* Same hard cap as the HTML listing.  This walk runs to
               completion inside one lwIP callback, and a partial
               multistatus reads as a complete listing to the client, so a
               directory past the cap is refused rather than listed in part. */
            if (++nchild > WS_LISTING_HARD_CAP) {
               f_closedir(&dir);
               sb_free(&b);
               return ws_error(c, 503, "Service Unavailable",
                               "Too many entries in that folder to list.");
            }

            sb_init(&url);
            if (!is_root) sb_urlpath(&url, sdpath);
            sb_putc(&url, '/');
            sb_urlpath(&url, chld.fname);
            if (child_is_dir) sb_putc(&url, '/');
            /* Propagate OOM: a partial multistatus would be reported
               to the client as a complete listing, and files would
               silently disappear from the WebDAV view.  Bail with
               503 so the client retries. */
            if (url.failed || url.data == NULL) {
               sb_free(&url);
               f_closedir(&dir);
               sb_free(&b);
               return ws_oom(c);
            }
            dav_emit_response(&b, url.data, child_is_dir,
                              (uint32_t)chld.fsize, chld.fname,
                              chld.fdate, chld.ftime);
            sb_free(&url);
            if (b.failed) {
               f_closedir(&dir);
               sb_free(&b);
               return ws_oom(c);
            }
            /* Record the child's FILINFO for the cache.  Build the
               decoded SD path the way ws_propfind_cache_lookup expects
               to see from a future PROPFIND request (the same shape
               that dav_url_to_sdpath produces). */
            {
               char child_sdpath[WS_PATH_MAX];
               int n = is_root
                     ? snprintf(child_sdpath, sizeof child_sdpath, "/%s", chld.fname)
                     : snprintf(child_sdpath, sizeof child_sdpath, "%s/%s", sdpath, chld.fname);
               if (n > 0 && (size_t)n < sizeof child_sdpath) {
                  ws_propfind_cache_add(child_sdpath, &chld);
               }
            }
         }
         f_closedir(&dir);
         if (rfr != FR_OK) {
            /* A card error mid-walk is not the end of the directory: a 207
               here would be taken as the authoritative listing. */
            sb_free(&b);
            return ws_error(c, 503, "Service Unavailable",
                            "The SD card could not be read.");
         }
      }
      ws_propfind_cache_commit();
   }

   sb_puts(&b, "</D:multistatus>");

   if (b.failed) {
      sb_free(&b);
      return ws_oom(c);
   }

   {
      ws_strbuf_t r;
      sb_init(&r);
      sb_printf(&r,
                "HTTP/1.1 207 Multi-Status\r\n"
                "Content-Type: application/xml; charset=\"utf-8\"\r\n"
                "Content-Length: %lu\r\n"
                "DAV: 1, 2\r\n"
                "MS-Author-Via: DAV\r\n"
                "%s"
                "\r\n",
                (unsigned long)b.len, ws_connection_hdr(c));
      sb_write(&r, b.data, b.len);
      sb_free(&b);

      if (r.failed) {
         sb_free(&r);
         return ws_oom(c);
      }
      if (wifi_debug_enabled())
         wifi_debug_printf("RESP 207 Multi-Status : PROPFIND '%s' depth=%d\n",
                           sdpath, depth);
      free(c->out);
      c->out = r.data;
      c->out_len = r.len;
      c->out_sent = 0u;
      c->bytes_queued = 0u;
      c->bytes_acked = 0u;
      c->state = CONN_SEND_MEM;
      conn_pump(c);
   }
   return true;
}

/* Build and queue the response for the PUT that has just received its
   last body byte.  201 Created for a new file, 204 No Content if an
   existing file was overwritten. */
static bool dav_put_send_response(ws_conn_t *c)
{
   ws_strbuf_t r;

   sb_init(&r);
   sb_printf(&r,
             "HTTP/1.1 %d %s\r\n"
             "Content-Length: 0\r\n"
             "%s"
             "\r\n",
             c->dav_put_status, c->dav_put_status_text,
             ws_connection_hdr(c));
   return ws_install_response(c, &r, CONN_SEND_MEM);
}

/* Drain n bytes from `data` into the open PUT temp file.  When the byte
   counter hits zero, close the temp, atomically rename it over the
   target, and queue the response.  Any failure path unlinks the temp
   so a partial upload never lingers on the SD card.

   The same routine also drives the "unauthenticated drain" used by the
   401-after-Expect: 100-continue workaround for Windows Explorer's
   MiniRedirector (see route_dav_put / process_request).  In that mode
   dav_put_open is false, the bytes get silently discarded, and once
   dav_remaining hits zero we send the digest challenge instead of
   201/204. */
/* Write `len` body bytes to the open PUT temp file, or discard them if
   dav_put_open is false (the unauthenticated-drain mode).  Shared by
   the Content-Length sink (dav_put_consume) and the chunked-body sink
   (dav_put_consume_chunked) below - neither decides on its own when
   the body ends, so the "close + rename + respond" tail lives
   separately in dav_put_finish(). */
/* Flush whatever has accumulated in the dl_buf PUT staging buffer to the
   temp file in a single f_write.  Called both when the buffer fills to a
   whole WS_FILE_CHUNK (sector-aligned -> FatFs multiblock CMD25) and, for
   the trailing partial buffer, from dav_put_finish before f_close.

   Returns true on success.  On a write error it tears the temp file down
   (closing it and unlinking the ".part" file, so the pre-existing target is
   left untouched), queues a 507 response, and returns **false** so the
   caller stops feeding the body and does NOT proceed to the target
   unlink/rename.  Note ws_error itself returns true (response queued, keep
   the connection to send it), so the 507 is queued and false is returned
   explicitly - the caller must keep the connection alive, not abort it. */
static bool dav_put_flush(ws_conn_t *c)
{
   UINT bw = 0u;

   if (c->dav_put_buf_len == 0u)
      return true;
   /* In-place mode patches the live target, so the entry-time busy
      check is not enough: a long body streams for seconds and the
      Beeb can start the LUN (or MMFS can open the MMB) mid-transfer.
      Re-check before every 32 KB burst - a string compare - and stop
      with 423 rather than keep interleaving writes under BeebSCSI.
      Bytes already flushed have patched the file (there is no temp
      to roll back), but stopping bounds the damage and the client's
      write ordering keeps the catalogue consistent. */
   if (c->dav_put_in_place && beeb_path_busy(c->dav_put_target)) {
      f_close(&c->write_file.dav);
      c->dav_put_open = false;
      c->dav_put_buf_len = 0u;
      (void)ws_error(c, 423, "Locked", WS_BUSY_MSG);
      return false;
   }
   if (f_write(&c->write_file.dav, c->dl_buf, (UINT)c->dav_put_buf_len, &bw)
          != FR_OK || bw != c->dav_put_buf_len) {
      f_close(&c->write_file.dav);
      c->dav_put_open = false;
      c->dav_put_buf_len = 0u;
      /* In-place mode has no temp: tmppath is empty then, and the
         target (partially patched, but at least present) is kept. */
      if (c->dav_put_tmppath[0] != '\0')
         (void)f_unlink(c->dav_put_tmppath);
      (void)ws_error(c, 507, "Insufficient Storage",
                     "Writing to the SD card failed.");
      return false;
   }
   c->dav_put_buf_len = 0u;
   return true;
}

static bool dav_put_write_bytes(ws_conn_t *c, const uint8_t *data, size_t len)
{
   if (len == 0u)
      return true;
   if (c->kn_buf != NULL) {
      if (kn_append(c, data, len))
         return true;
      kn_discard(c);
      (void)ws_error(c, 413, "Payload Too Large",
                     "kernel.now is longer than it said, or than 4 MB.");
      return false;
   }
   if (!c->dav_put_open)
      /* Deliberate unauthenticated drain swallows the body; any OTHER
         closed-file state here means the temp file went away mid-transfer
         (write failure already reported, or the Beeb revoked the LUN).
         Failing keeps a truncated upload from finishing with 201. */
      return c->dav_put_draining;

   /* Copy into dl_buf, flushing each time it fills to a full chunk.  A
      single TCP segment (~1460 B) never spans more than one flush, but the
      loop handles arbitrary len defensively. */
   while (len > 0u) {
      size_t space = WS_FILE_CHUNK - c->dav_put_buf_len;
      size_t n     = (len < space) ? len : space;

      memcpy(c->dl_buf + c->dav_put_buf_len, data, n);
      c->dav_put_buf_len += n;
      data += n;
      len  -= n;
      if (c->dav_put_buf_len == WS_FILE_CHUNK && !dav_put_flush(c))
         return false;
   }
   return true;
}

/* The PUT body has been fully received (Content-Length hit zero, or
   the chunked terminator was seen): close the temp file, replace the
   target, and queue the response - or, in unauthenticated-drain mode,
   hand off to the digest challenge. */
static bool dav_put_finish(ws_conn_t *c)
{
   if (c->kn_buf != NULL) {
      int         status;
      const char *why = kn_take(c, &status);
      if (why != NULL)
         return ws_error(c, status, kn_status_text(status), why);
      return dav_put_send_response(c);   /* the restart follows, from webserver_poll */
   }
   if (c->dav_put_open) {
      FRESULT fr;
      if (!dav_put_flush(c))
         return true;   /* trailing flush failed: 507 queued, temp gone,
                           target intact.  Keep the connection to send the
                           507; do NOT fall through to the unlink/rename. */
      fr = f_close(&c->write_file.dav);
      c->dav_put_open = false;
      if (fr != FR_OK) {
         if (c->dav_put_tmppath[0] != '\0')      /* in-place has no temp */
            (void)f_unlink(c->dav_put_tmppath);
         return ws_error(c, 500, "Internal Server Error",
                         "Could not close the uploaded file.");
      }
   }
   /* Atomic-ish replace: drop the existing target if any (f_rename
      on FatFs fails if the destination exists), then rename.  If
      the unlink succeeds but the rename then fails we've destroyed
      the original; mitigate by renaming the temp back to a
      recoverable name first.  In practice f_rename within the same
      FAT directory does not allocate, so the failure window is
      extremely small. */
   /* Unauthenticated drain finished: hand control to the digest
      challenge.  No file work was performed; nothing on the SD
      card has been touched. */
   if (c->dav_put_draining) {
      c->dav_put_draining = false;
      return ws_send_auth_challenge(c, false);
   }
   /* In-place ranged write: the bytes are already in the target file
      and there is no temp to rename - but the f_close above stamped
      the FF_FS_NORTC default date, so restore the mtime captured at
      entry (best-effort, mirroring the rename path), then invalidate
      the caches and reply. */
   if (c->dav_put_in_place) {
      FILINFO keep;
      keep.fdate = c->dav_put_keep_fdate;
      keep.ftime = c->dav_put_keep_ftime;
      (void)f_utime(c->dav_put_target, &keep);
      c->dav_put_in_place = false;
      ws_fs_mutated();
      mtp_fs_notify_object_changed(c->dav_put_target);
      return dav_put_send_response(c);
   }
   /* Preserve the existing target's timestamp across the replace.  Windows
      Explorer sets the file's real modification time with a PROPPATCH on the
      LOCK-null placeholder BEFORE it sends the content PUT, so the date lives
      on the target we are about to overwrite - but the freshly written temp
      carries only the FF_FS_NORTC default (2026-02-04).  Without carrying the
      old date forward the copied file always shows that default (the user's
      report; MTP, which stamps its own SendObjectInfo date, was unaffected).
      A later PROPPATCH, if the client sends one after the PUT, still wins via
      dav_apply_win32_mtime.  If there is no existing target the temp keeps its
      default, as before. */
   {
      FILINFO old_fno;
      bool     had_date = (f_stat(c->dav_put_target, &old_fno) == FR_OK);

      /* A long upload streams into the .part file for seconds, and the Beeb
         can start the LUN in that window - so re-check here rather than
         trusting the check at PUT entry. Drop the temp and fail: better a
         failed upload than an image replaced under a running BeebSCSI. */
      if (beeb_path_busy(c->dav_put_target)) {
         (void)f_unlink(c->dav_put_tmppath);
         return ws_error(c, 423, "Locked", WS_BUSY_MSG);
      }

      (void)f_unlink(c->dav_put_target);
      if (f_rename(c->dav_put_tmppath, c->dav_put_target) != FR_OK) {
         (void)f_unlink(c->dav_put_tmppath);
         return ws_error(c, 500, "Internal Server Error",
                         "Could not finalize the uploaded file.");
      }
      /* The PROPFIND cache was invalidated when this request was PARSED,
         which for a PUT is seconds before the data actually lands. Another
         connection PROPFINDing in that window re-caches the pre-PUT size and
         mtime, and would then serve them for the rest of the TTL. Invalidate
         again HERE, where the filesystem really changed. */
      ws_fs_mutated();
      if (had_date) {
         FILINFO keep;
         keep.fdate = old_fno.fdate;
         keep.ftime = old_fno.ftime;
         (void)f_utime(c->dav_put_target, &keep);   /* best-effort */
      }
   }
   /* Nudge a connected MTP host to refresh: 201 = new object, 204 = an
      existing object whose contents changed. */
   if (c->dav_put_status == 201)
      mtp_fs_notify_object_added(c->dav_put_target);
   else
      mtp_fs_notify_object_changed(c->dav_put_target);
   return dav_put_send_response(c);
}

static bool dav_put_consume(ws_conn_t *c, const uint8_t *data, size_t len)
{
   size_t take = (len < c->dav_remaining) ? len : c->dav_remaining;

   if (!dav_put_write_bytes(c, data, take))
      return true;   /* write failed: 507 queued, temp gone, target intact.
                        Keep the connection (return true, NOT abort) so the
                        507 is sent; do not decrement/finish/rename. */
   c->dav_remaining -= (uint32_t)take;
   if (c->dav_remaining == 0u)
      return dav_put_finish(c);
   return true;
}

/* Incrementally decode an HTTP "Transfer-Encoding: chunked" PUT body
   (RFC 9112 §7.1) across however many TCP segments it arrives in, and
   feed the decoded data bytes to the same sink dav_put_consume uses
   for a fixed Content-Length.  Chunk extensions are skipped and
   trailer fields are read and discarded (RFC 9112 §7.1.2).

      chunk        = chunk-size [ chunk-ext ] CRLF chunk-data CRLF
      chunk-size   = 1*HEXDIG
      last-chunk   = 1*("0") [ chunk-ext ] CRLF
      trailer-part = *( field-line CRLF )
   and the body ends at the blank line after the last-chunk / trailer-part. */
static bool dav_put_consume_chunked(ws_conn_t *c, const uint8_t *data,
                                    size_t len, size_t *consumed)
{
   size_t pos = 0u;

   while (pos < len) {
      if (c->dav_chunk_state == DAV_CHUNK_SIZE ||
          c->dav_chunk_state == DAV_CHUNK_TRAILER) {
         /* Accumulate one CRLF-terminated line a byte at a time; both
            states share this loop and differ only in what a completed
            line means (see below). */
         while (pos < len) {
            uint8_t ch = data[pos++];
            if (ch != '\n') {
               if (ch != '\r') {
                  if (c->dav_chunk_linelen < sizeof c->dav_chunk_linebuf)
                     c->dav_chunk_linebuf[c->dav_chunk_linelen++] = (char)ch;
                  else
                     c->dav_chunk_line_overflow = true;
               }
               continue;
            }
            if (c->dav_chunk_state == DAV_CHUNK_TRAILER) {
               bool blank = (c->dav_chunk_linelen == 0u);
               c->dav_chunk_linelen = 0u;
               c->dav_chunk_line_overflow = false;   /* trailers are discarded */
               if (blank) {
                  if (consumed != NULL) *consumed = pos;
                  return dav_put_finish(c);    /* trailer-part terminator */
               }
               break;                          /* discard, read the next line */
            }
            {
               size_t   n = c->dav_chunk_linelen;
               uint32_t size = 0u;
               /* An over-long size line must be REJECTED, not truncated:
                  dropping the tail can leave a prefix that parses as 0,
                  which reads as the last-chunk and would silently commit a
                  short file as "201 Created". */
               bool     bad = (n == 0u) || c->dav_chunk_line_overflow;
               size_t   i;
               for (i = 0u; !bad && i < n; i++) {
                  char     h = c->dav_chunk_linebuf[i];
                  int      nib;
                  uint32_t d;
                  if (h == ';')
                     break;                    /* chunk-ext: ignore the rest */
                  nib = text_hex_nibble(h);
                  if (nib < 0) { bad = true; break; }
                  d = (uint32_t)nib;
                  if (size > (0x7FFFFFFFu - d) / 16u) { bad = true; break; }
                  size = size * 16u + d;
               }
               c->dav_chunk_linelen = 0u;
               c->dav_chunk_line_overflow = false;
               if (bad) {
                  if (consumed != NULL) *consumed = pos;
                  kn_discard(c);   /* a kernel.now PUT ends here too */
                  return ws_error(c, 400, "Bad Request",
                                  "Malformed chunk size.");
               }
               c->dav_chunk_remaining = size;
               c->dav_chunk_state = (size == 0u) ? DAV_CHUNK_TRAILER
                                                  : DAV_CHUNK_DATA;
            }
            break;
         }
      } else if (c->dav_chunk_state == DAV_CHUNK_DATA) {
         size_t avail = len - pos;
         size_t take  = (avail < c->dav_chunk_remaining) ? avail
                                                          : c->dav_chunk_remaining;
         if (c->dav_put_draining) {
            /* No Content-Length to size the drain up-front (unlike the
               cl <= WS_DRAIN_MAX_BYTES check in process_request), so the
               cap is enforced cumulatively here instead. */
            if ((uint64_t)c->dav_chunk_drained + take > WS_DRAIN_MAX_BYTES) {
               if (consumed != NULL) *consumed = pos;
               return ws_error(c, 413, "Payload Too Large",
                               "Unauthenticated PUT body exceeds the drain limit.");
            }
            c->dav_chunk_drained += (uint32_t)take;
         }
         if (!dav_put_write_bytes(c, data + pos, take)) {
            /* write failed: 507 queued, temp gone, target intact.  Keep the
               connection alive to send the 507 (return true, not abort). */
            if (consumed != NULL) *consumed = pos;
            return true;
         }
         pos += take;
         c->dav_chunk_remaining -= (uint32_t)take;
         if (c->dav_chunk_remaining == 0u)
            c->dav_chunk_state = DAV_CHUNK_DATA_CRLF;
      } else {   /* DAV_CHUNK_DATA_CRLF: skip the 2 bytes after chunk-data */
         if (c->dav_chunk_remaining == 0u)
            c->dav_chunk_remaining = 2u;
         size_t avail = len - pos;
         size_t take  = (avail < c->dav_chunk_remaining) ? avail
                                                          : c->dav_chunk_remaining;
         pos += take;
         c->dav_chunk_remaining -= (uint32_t)take;
         if (c->dav_chunk_remaining == 0u)
            c->dav_chunk_state = DAV_CHUNK_SIZE;
      }
   }
   if (consumed != NULL) *consumed = pos;
   return true;
}

/* The PUT's sink is ready (the .part file, or a kernel.now buffer): set up
   the body framing, answer Expect: 100-continue, and take any body bytes
   that arrived with the headers.  status is the reply on success. */
static bool dav_put_begin_body(ws_conn_t *c, bool te_chunked,
                               uint32_t content_length, int body_at,
                               int status, const char *status_text)
{
   c->dav_put_buf_len    = 0u;
   c->dav_put_chunked    = te_chunked;
   c->dav_remaining      = content_length;      /* unused while te_chunked */
   c->dav_chunk_state    = DAV_CHUNK_SIZE;
   c->dav_chunk_remaining= 0u;
   c->dav_chunk_linelen  = 0u;
   c->dav_put_status     = status;
   c->dav_put_status_text= status_text;

   c->state = CONN_RECV_DAV_PUT;

   /* Expect: 100-continue handshake (RFC 9110 §10.1.1).  Windows
      Explorer's MiniRedirector sends "Expect: 100-continue" on every
      PUT and refuses to transmit the body until it sees a
      "HTTP/1.1 100 Continue" interim response.  Without this reply
      Windows hangs on the empty pipe; one TCP keep-alive byte slips
      through after a few seconds and then the connection times out.
      Combined with Windows' DELETE-before-PUT overwrite pattern, the
      target ends up removed and never replaced - exactly the
      "transfer stops after one byte, file gone" symptom.

      Cyberduck and other DAV clients don't send Expect, so they hit
      none of this and work today.

      The 100 response is written directly to the pcb; it is NOT
      queued via c->out because the FINAL response (201/204) also
      uses c->out and we'd lose it.  tcp_output flushes the small
      25-byte write immediately so Windows starts the body before the
      next ws_recv callback. */
   ws_send_100_continue_if_expected(c);

   /* The HTTP-header parse may have buffered some of the body already. */
   if ((size_t)body_at < c->reqhdr_len) {
      size_t already = c->reqhdr_len - (size_t)body_at;
      return te_chunked
          ? dav_put_consume_chunked(c, (const uint8_t *)c->reqhdr + body_at,
                          already, NULL)
           : dav_put_consume(c, (const uint8_t *)c->reqhdr + body_at, already);
   }
   /* Zero-length PUT (Content-Length model only): close + reply immediately. */
   if (!te_chunked && content_length == 0u)
      return dav_put_consume(c, NULL, 0u);

   return true;
}

static bool route_dav_put(ws_conn_t *c, const char *rawpath, int body_at,
                          const char *query)
{
   char    sdpath[WS_PATH_MAX];
   char    len_hdr[24];
   char    te_hdr[32];
   char    off_str[16];
   FILINFO fno;
   uint32_t content_length = 0u;
   uint32_t offset = 0u;
   bool    in_place = false;
   const char *p;
   bool    target_existed;

   /* ?offset=N selects the in-place ranged-write mode (see the
      dav_put_in_place field).  Parse it up front so a malformed value
      is a clean 400 rather than a whole-file replace the client did
      not ask for. */
   if (text_query_param(query, "offset", off_str, sizeof off_str)) {
      if (off_str[0] == '\0')
         return ws_error(c, 400, "Bad Request", "Malformed offset.");
      for (p = off_str; *p != '\0'; ++p) {
         if (*p < '0' || *p > '9')
            return ws_error(c, 400, "Bad Request", "Malformed offset.");
         /* Saturate rather than reject: FAT files run to 4 GiB-1, so
            any 32-bit offset can be legal; a saturated (or merely
            huge) value is rejected by the honest past-end-of-file
            check below. */
         if (offset > (UINT32_MAX - 9u) / 10u) {
            offset = UINT32_MAX;
            continue;
         }
         offset = (offset * 10u) + (uint32_t)(*p - '0');
      }
      in_place = true;
   } else if (query != NULL && query[0] != '\0') {
      /* A PUT with a query string it does not understand is far more
         likely a mistyped ?offset than a whole-file upload: refusing
         is cheap, silently replacing a 100 MB image with a 256-byte
         patch body is not.  Ordinary WebDAV clients never send a
         query on PUT, so nothing legitimate is turned away. */
      return ws_error(c, 400, "Bad Request",
                      "Unrecognised query on PUT - an in-place write "
                      "needs ?offset=N.");
   }

   /* Any successful PUT changes a child's FILINFO; drop the per-
      directory cache so the next PROPFIND fetches fresh data.
      Invalidating up-front (rather than only on the success branch
      that calls f_rename) keeps the bookkeeping local to one line. */
   ws_fs_mutated();

   if (!dav_url_to_sdpath(rawpath, sdpath, sizeof sdpath))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");
   if (ws_is_root(sdpath))
      return ws_method_not_allowed(c,
                                   "OPTIONS, GET, HEAD, PROPFIND, PROPPATCH",
                                   "PUT on the root is not allowed.");
   /* The Beeb holds a started LUN's image open with a cluster link map, and
      FatFs does not reference-count - replacing it under BeebSCSI corrupts
      whatever later owns those clusters. *BYE on the Beeb stops the LUN.
      Re-checked at the rename in dav_put_finish(), since the LUN can start
      while a long upload is still streaming into the .part file. */
   if (beeb_path_busy(sdpath))
      return ws_error(c, 423, "Locked", WS_BUSY_MSG);

   /* RFC 7230 §3.3.1 / RFC 9112 §6.1: if Transfer-Encoding is present it
      takes precedence over Content-Length.  Decoded below by
      dav_put_consume_chunked() instead of the fixed-length sink -
      needed because Windows Explorer's MiniRedirector uses chunked
      PUTs in some client/registry configurations; rejecting them
      outright (as this server used to, with a 501) surfaces to the
      user as a generic "cannot perform the requested operation" copy
      failure (Win32 0x8007003A) with no indication a PUT was even the
      cause, since reads/PROPFIND never carry a body and so are never
      affected. */
   /* ws_find_header truncates a value that does not fit its buffer and
      still reports success; for the two headers that decide the body's
      framing a truncated value must not be evaluated ("identity;q=<22
      chars>, chunked" lost the "chunked" and the body was parsed as a
      pipelined request).  Same length test as start_download's Range. */
   bool te_present = ws_find_header(c->reqhdr, c->reqhdr_len, "Transfer-Encoding",
                                    te_hdr, sizeof te_hdr);
   if (te_present && strlen(te_hdr) + 2u > sizeof te_hdr)
      return ws_error(c, 400, "Bad Request", "Transfer-Encoding too long.");
   bool te_chunked = te_present && ws_strcasestr(te_hdr, "chunked") != NULL;

   if (!te_chunked) {
      /* Content-Length is required for the fixed-length streaming model. */
      if (!ws_find_header(c->reqhdr, c->reqhdr_len, "Content-Length",
                          len_hdr, sizeof len_hdr))
         return ws_error(c, 411, "Length Required",
                         "PUT requires a Content-Length.");
      if (strlen(len_hdr) + 2u > sizeof len_hdr)
         return ws_error(c, 400, "Bad Request", "Malformed Content-Length.");
      /* Parse the digit string into a uint32_t, rejecting both
         non-digits and overflow.  Reject sizes that would wrap the
         counter up front: it is a uint32_t and the streaming model
         doesn't track anything bigger, so a value that wraps would let
         the client confuse the server about where the upload should
         end.  Anything below 4 GiB fits - which is also FAT32's file
         size limit, and a Domesday side's video.pvf is ~2.9 GB.  An
         explicit 413 is the right reply per RFC 9110 §15.5.14. */
      for (p = len_hdr; *p != '\0'; ++p) {
         if (*p < '0' || *p > '9')
            return ws_error(c, 400, "Bad Request",
                            "Malformed Content-Length.");
         if (content_length > (UINT32_C(0xFFFFFFFF) - 9u) / 10u)
            return ws_error(c, 413, "Payload Too Large",
                            "Content-Length exceeds the PUT size limit.");
         content_length = (content_length * 10u) + (uint32_t)(*p - '0');
      }
   }

   /* kernel.now in the root is never written: it is a restart. */
   if (ws_is_kernel_now(sdpath)) {
      int         status;
      const char *why;
      if (in_place)
         return ws_error(c, 400, "Bad Request",
                         "kernel.now cannot be written in place.");
      why = kn_begin(c, te_chunked ? 0u : content_length, &status);
      if (why != NULL)
         return ws_error(c, status, kn_status_text(status), why);
      /* Explorer LOCKs a new name before it PUTs, and route_dav_lock leaves
         an empty placeholder for its PROPFIND - not wanted for this one. */
      if (f_stat(sdpath, &fno) == FR_OK && fno.fsize == 0u
          && (fno.fattrib & AM_DIR) == 0u
          && f_unlink(sdpath) == FR_OK)
         mtp_fs_notify_object_removed(sdpath);
      c->dav_put_target[0]  = '\0';
      c->dav_put_tmppath[0] = '\0';
      return dav_put_begin_body(c, te_chunked, content_length, body_at,
                                201, "Created");
   }

   target_existed = f_stat(sdpath, &fno) == FR_OK;
   if (target_existed && (fno.fattrib & AM_DIR) != 0u)
      return ws_error(c, 409, "Conflict",
                      "Cannot PUT over an existing directory.");

   if (wifi_debug_enabled()) {
      wifi_debug_printf("PUT target='%s' te_chunked=%u cl=%lu existed=%u off=%lu\n",
                        sdpath,
                        te_chunked ? 1u : 0u,
                        (unsigned long)content_length,
                        target_existed ? 1u : 0u,
                        in_place ? (unsigned long)offset : 0ul);
   }

   /* In-place mode: write the body into the existing file at `offset`.
      Deliberately narrower than a normal PUT - it never creates a
      file, never grows one, and requires an exact Content-Length (a
      chunked body's size isn't known up front, so its bounds can't be
      pre-checked).  Used by /Pi1MHz/disc.html to patch disc images
      (insert an MMB slot, add a DFS file) without re-uploading the
      whole image.  The busy interlock above gates entry; because
      in-place bytes cannot be rolled back the way the temp+rename
      path's can, dav_put_flush re-checks it before every burst. */
   if (in_place) {
      if (te_chunked)
         return ws_error(c, 400, "Bad Request",
                         "A ranged PUT requires a Content-Length.");
      if (!target_existed)
         return ws_error(c, 404, "Not Found",
                         "Ranged PUT cannot create a file.");
      if (offset > (uint32_t)fno.fsize
          || content_length > (uint32_t)fno.fsize - offset)
         return ws_error(c, 416, "Range Not Satisfiable",
                         "The write would run past the end of the file.");
      if (content_length == 0u) {
         /* nothing to do - answer like the CL=0 probe below */
         ws_strbuf_t r;
         sb_init(&r);
         sb_printf(&r,
                   "HTTP/1.1 204 No Content\r\n"
                   "Content-Length: 0\r\n"
                   "%s"
                   "\r\n",
                   ws_connection_hdr(c));
         return ws_install_response(c, &r, CONN_SEND_MEM);
      }
      strlcpy(c->dav_put_target, sdpath, sizeof c->dav_put_target);
      c->dav_put_tmppath[0] = '\0';          /* nothing to unlink on abort */
      /* The patch's f_close restamps the FF_FS_NORTC default date; keep
         the target's real mtime (often set by a client PROPPATCH) the
         same way the rename path does. */
      c->dav_put_keep_fdate = fno.fdate;
      c->dav_put_keep_ftime = fno.ftime;
      if (f_open(&c->write_file.dav, sdpath,
                 FA_WRITE | FA_OPEN_EXISTING) != FR_OK)
         return ws_error(c, 409, "Conflict",
                         "Could not open the file for writing.");
      if (f_lseek(&c->write_file.dav, offset) != FR_OK) {
         f_close(&c->write_file.dav);
         return ws_error(c, 500, "Internal Server Error",
                         "Seeking within the file failed.");
      }
      c->dav_put_open       = true;
      c->dav_put_in_place   = true;
      c->dav_put_buf_len    = 0u;
      c->dav_put_chunked    = false;
      c->dav_remaining      = content_length;
      c->dav_put_status     = 204;
      c->dav_put_status_text= "No Content";
      c->state = CONN_RECV_DAV_PUT;
      ws_send_100_continue_if_expected(c);
      if ((size_t)body_at < c->reqhdr_len) {
         size_t already = c->reqhdr_len - (size_t)body_at;
         return dav_put_consume(c, (const uint8_t *)c->reqhdr + body_at,
                                already);
      }
      return true;
   }

   /* Windows Explorer's MiniRedirector write-permission probe.
      Before sending the real PUT body, Windows issues a PUT with
      Content-Length: 0 to test whether the server will accept the
      write at all (auth OK, target writable, etc.).  A strictly
      RFC-compliant "PUT with empty body = create empty resource"
      reaction unlinks the existing file and replaces it with an
      empty one - which destroys the user's data before the real
      upload even begins.  Symptom in the trace:
          PUT /file CL='0'
          PUT-body: +0 bytes
          PUT: rename '/file.part' -> '/file'    <- file is now 0 B
          ...real PUT then DELETE rolls back...

      For an EXISTING target we treat CL=0 as a no-op probe and
      reply 204 No Content without touching the file - the user's
      data is preserved, and the subsequent LOCK/HEAD/PUT real-
      upload sequence proceeds normally.

      For a NEW target we still fall through to the regular temp+
      rename path so an empty file is created at the target.  Some
      Windows MiniRedirector versions follow the CL=0 probe with a
      HEAD on the same path before issuing the real PUT; if the
      file does not yet exist Windows treats the 404 as evidence
      the upload "failed" and rolls back with DELETE.  Honouring
      RFC 4918 / 9110 ("PUT with empty body creates an empty
      resource") on first creation keeps the HEAD succeeding.  A
      chunked PUT never hits this branch: its length isn't known until
      the terminating chunk, so te_chunked always falls through to the
      regular temp+rename path below. */
   if (!te_chunked && content_length == 0u && target_existed) {
      ws_strbuf_t r;
      if (wifi_debug_enabled())
         wifi_debug_printf("PUT: CL=0 probe on existing target, noop reply\n");
      sb_init(&r);
      sb_printf(&r,
                "HTTP/1.1 204 No Content\r\n"
                "Content-Length: 0\r\n"
                "%s"
                "\r\n",
                ws_connection_hdr(c));
      return ws_install_response(c, &r, CONN_SEND_MEM);
   }

   /* A CL=0 PUT on a NEW target deliberately falls through to the
      temp+rename path below, so an empty file really is created at
      sdpath.  Answering 204 without creating it (and virtualizing only
      HEAD) is not enough: Explorer verifies the probe with PROPFIND,
      which stats the filesystem and would 404, and it reads that 404 as
      a failed upload and rolls back with DELETE. */

   /* Write to a temp file in the same directory so the eventual rename
      is atomic and a mid-upload disconnect cannot destroy the existing
      file at sdpath.  The temp name is "<target>.part"; if a previous
      aborted upload left a stale .part we overwrite it (FA_CREATE_ALWAYS). */
   strlcpy(c->dav_put_target, sdpath, sizeof c->dav_put_target);
   {
      int tn = snprintf(c->dav_put_tmppath, sizeof c->dav_put_tmppath,
                        "%s.part", sdpath);
      if (tn <= 0 || (size_t)tn >= sizeof c->dav_put_tmppath)
         return ws_error(c, 414, "URI Too Long",
                         "Target path is too long for a temp upload.");
   }

   {
      FRESULT fr = f_open(&c->write_file.dav, c->dav_put_tmppath,
                          FA_CREATE_ALWAYS | FA_WRITE);
      /* No volume: the card is ejected (or unreadable) - not the client's
         fault, and a retry later will work, as a GET there gets too. */
      if (fr == FR_NOT_ENABLED || fr == FR_NOT_READY)
         return ws_error(c, 503, "Service Unavailable",
                         "The SD card could not be read.");
      if (fr != FR_OK)
         return ws_error(c, 409, "Conflict",
                         "Cannot create the target (missing parent folder?).");
   }
   c->dav_put_open       = true;
   return dav_put_begin_body(c, te_chunked, content_length, body_at,
                             target_existed ? 204 : 201,
                             target_existed ? "No Content" : "Created");
}

/* Recursive DELETE for a collection: f_unlink only succeeds on files
   and empty directories, so walk the tree depth-first and unlink
   each child before unlinking its parent.  RFC 4918 §9.6.1 says
   DELETE on a collection MUST behave as DELETE with Depth: infinity.
   Bounded recursion (DAV_DELETE_MAX_DEPTH) keeps the stack budget
   predictable - each level adds one DIR (~600 bytes) plus the local
   FILINFO and the path buffer below.  Returns the first FRESULT
   that wasn't FR_OK, or FR_OK on full success. */
#define DAV_DELETE_MAX_DEPTH 16u
static FRESULT dav_delete_tree(char *path, size_t path_max, unsigned depth)
{
   DIR     dir;
   FILINFO fno;
   FRESULT fr;
   size_t  base_len;

   if (depth >= DAV_DELETE_MAX_DEPTH)
      return FR_DENIED;       /* too deep - refuse rather than overflow */

   fr = f_opendir(&dir, path);
   if (fr != FR_OK)
      return fr;

   base_len = strlen(path);
   while ((fr = f_readdir(&dir, &fno)) == FR_OK && fno.fname[0] != '\0') {
      size_t name_len = strlen(fno.fname);

      /* path = "<base>/<child>" - bail with FR_DENIED if it doesn't fit.
         path_max is the caller's buffer size; we need '/' + name + NUL. */
      if (base_len + 1u + name_len + 1u > path_max) {
         fr = FR_DENIED;
         break;
      }
      path[base_len] = '/';
      memcpy(&path[base_len + 1u], fno.fname, name_len + 1u);

      if ((fno.fattrib & AM_DIR) != 0u) {
         fr = dav_delete_tree(path, path_max, depth + 1u);
         if (fr != FR_OK)
            break;
      }
      fr = f_unlink(path);
      if (fr != FR_OK)
         break;

      path[base_len] = '\0';
   }

   path[base_len] = '\0';
   f_closedir(&dir);
   return fr;
}

static bool route_dav_delete(ws_conn_t *c, const char *rawpath)
{
   char    sdpath[WS_PATH_MAX];
   FILINFO fno;
   FRESULT fr;

   ws_fs_mutated();

   if (!dav_url_to_sdpath(rawpath, sdpath, sizeof sdpath))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");
   if (ws_is_root(sdpath))
      return ws_error(c, 403, "Forbidden", "Refusing to delete the root.");
   if (ws_private_path(sdpath, true))
      return ws_error(c, 403, "Forbidden", "config_private: that holds Pi1MHz.cfg.");
   /* Also covers a collection holding a started LUN's image, so the
      depth-infinity walk below cannot descend into one. */
   if (beeb_path_busy(sdpath))
      return ws_error(c, 423, "Locked", WS_BUSY_MSG);
   if (f_stat(sdpath, &fno) != FR_OK)
      return ws_error(c, 404, "Not Found", "No such resource.");

   /* RFC 4918 §9.6.1: DELETE on a collection acts as DELETE with
      Depth: infinity.  Walk depth-first via dav_delete_tree, then
      unlink the (now-empty) collection itself.  For a regular file
      f_unlink does the job in one call. */
   if ((fno.fattrib & AM_DIR) != 0u) {
      fr = dav_delete_tree(sdpath, sizeof sdpath, 0u);
      if (fr == FR_OK)
         fr = f_unlink(sdpath);
   } else {
      fr = f_unlink(sdpath);
   }

   if (fr != FR_OK) {
      if (fr == FR_DENIED)
         return ws_error(c, 409, "Conflict",
                         "Could not delete - too deep, locked, or read-only.");
      return ws_error(c, 500, "Internal Server Error",
                      "Delete failed.");
   }

   mtp_fs_notify_object_removed(sdpath);

   {
      ws_strbuf_t r;
      sb_init(&r);
      sb_printf(&r,
                "HTTP/1.1 204 No Content\r\n"
                "Content-Length: 0\r\n"
                "%s"
                "\r\n",
                ws_connection_hdr(c));
      if (!ws_install_response(c, &r, CONN_SEND_MEM))
         return false;
   }
   return true;
}

static bool route_dav_mkcol(ws_conn_t *c, const char *rawpath)
{
   char    sdpath[WS_PATH_MAX];
   char    cl_hdr[24];
   FRESULT fr;

   ws_fs_mutated();

   if (!dav_url_to_sdpath(rawpath, sdpath, sizeof sdpath))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");
   if (ws_is_root(sdpath))
      return ws_method_not_allowed(c,
                                   "OPTIONS, GET, HEAD, PROPFIND, PROPPATCH",
                                   "Root already exists.");

   /* RFC 4918 §9.3.1: a server that does not support the body of an
      MKCOL request MUST respond with 415 Unsupported Media Type.  We
      do not parse extended MKCOL bodies, so reject anything with a
      non-zero Content-Length rather than silently dropping it. */
   if (ws_find_header(c->reqhdr, c->reqhdr_len, "Content-Length",
                      cl_hdr, sizeof cl_hdr)
       && cl_hdr[0] != '\0' && cl_hdr[0] != '0') {
      return ws_error(c, 415, "Unsupported Media Type",
                      "MKCOL request bodies are not supported.");
   }

   fr = f_mkdir(sdpath);
   if (fr == FR_EXIST)
      return ws_method_not_allowed(c,
                                   "OPTIONS, GET, HEAD, PUT, DELETE, COPY, "
                                   "MOVE, PROPFIND, PROPPATCH, LOCK, UNLOCK",
                                   "Resource already exists.");
   if (fr == FR_NO_PATH)
      return ws_error(c, 409, "Conflict",
                      "Parent collection does not exist.");
   if (fr != FR_OK)
      return ws_error(c, 500, "Internal Server Error", "mkdir failed.");

   mtp_fs_notify_object_added(sdpath);

   {
      ws_strbuf_t r;
      sb_init(&r);
      sb_printf(&r,
                "HTTP/1.1 201 Created\r\n"
                "Content-Length: 0\r\n"
                "%s"
                "\r\n",
                ws_connection_hdr(c));
      if (!ws_install_response(c, &r, CONN_SEND_MEM))
         return false;
   }
   return true;
}

/* Extract the SD-path portion from a Destination: header.  The header is
   in the form "http://host[:port]/url-path"; we strip the scheme/host
   and URL-decode the path. */
static bool dav_destination_sdpath(const char *dest, char *out, size_t out_sz)
{
   const char *p = dest;
   const char *path;

   if (ws_prefix_ci_str(p, "http://"))  p += 7;
   else if (ws_prefix_ci_str(p, "https://")) p += 8;

   /* Skip host[:port] */
   path = strchr(p, '/');
   if (path == NULL)
      return false;

   return dav_url_to_sdpath(path, out, out_sz);
}

/* Queue the 201 Created / 204 No Content reply after a MOVE / COPY
   completes.  Shared between the MOVE fast path (which finishes inside
   route_dav_move_or_copy) and the per-tick COPY pump (which finishes
   in ws_copy_step). */
static bool dav_move_copy_send_response(ws_conn_t *c, bool dst_existed)
{
   ws_strbuf_t r;

   sb_init(&r);
   sb_printf(&r,
             "HTTP/1.1 %d %s\r\n"
             "Content-Length: 0\r\n"
             "%s"
             "\r\n",
             dst_existed ? 204 : 201,
             dst_existed ? "No Content" : "Created",
             ws_connection_hdr(c));
   return ws_install_response(c, &r, CONN_SEND_MEM);
}

/* One per-tick step of an active CONN_DAV_COPY: read one chunk from
   copy_src, write it to copy_dst, return.  At source EOF (or on any
   error) tear down the COPY state and queue the response.  Called
   from webserver_poll once per main-loop tick - exactly the same
   cadence the per-tick SDIO stages use, so the cooperative 1 MHz
   loop never sees more than one f_read + f_write per tick. */
static void ws_copy_step(ws_conn_t *c)
{
   UINT     br = 0u;
   UINT     bw = 0u;
   FRESULT  fr;

   if (c == NULL || c->state != CONN_DAV_COPY)
      return;

   /* The Beeb started the drive whose image we are writing, and took the LUN
      back. Discard the ".part" and leave the existing destination untouched.
      Checked here, in our own loop, because the SCSI path that revokes must
      not reach into lwIP or FatFs itself. */
   if (g_ws_copy_lun >= 0 && filesystemHostLunRevoked((uint8_t)g_ws_copy_lun)) {
      f_close(&c->copy_src); c->copy_src_open = false;
      f_close(&c->copy_dst); c->copy_dst_open = false;
      copy_discard_temp(c);
      ws_copy_slot_release(c);
      ws_fs_mutated();
      (void)ws_error(c, 423, "Locked",
                     "The Beeb took that image back mid-copy - type *BYE and retry.");
      return;
   }

   /* WS_READ_CHUNK, not the whole staging buffer: this runs one chunk per
      poll tick, and a 32 KB synchronous read blocks the loop four times
      longer than the download path was measured to tolerate. */
   fr = f_read(&c->copy_src, c->dl_buf, (UINT)WS_READ_CHUNK, &br);
   if (fr != FR_OK) {
      f_close(&c->copy_src); c->copy_src_open = false;
      f_close(&c->copy_dst); c->copy_dst_open = false;
      copy_discard_temp(c);
      ws_copy_slot_release(c);
      (void)ws_error(c, 500, "Internal Server Error",
                     "Read failed during COPY.");
      return;
   }

   if (br > 0u) {
      if (f_write(&c->copy_dst, c->dl_buf, br, &bw) != FR_OK || bw != br) {
         f_close(&c->copy_src); c->copy_src_open = false;
         f_close(&c->copy_dst); c->copy_dst_open = false;
         copy_discard_temp(c);
         ws_copy_slot_release(c);
         (void)ws_error(c, 507, "Insufficient Storage",
                        "Write failed during COPY.");
         return;
      }
      /* The TCP connection sees no traffic during a COPY, so ws_poll
         would otherwise eventually time it out at WS_POLL_LIMIT (~30s).
         Reset the counter on each chunk so the timeout only fires if
         the COPY makes no progress at all (e.g. a wedged SD card),
         not just because the file is large. */
      c->poll_count = 0u;
   }

   /* EOF when f_read produces less than a full chunk (or zero).  This
      matches the original do/while exit condition. */
   if (br < (UINT)WS_READ_CHUNK) {
      bool dst_existed = c->copy_dst_existed;
      f_close(&c->copy_src); c->copy_src_open = false;
      f_close(&c->copy_dst); c->copy_dst_open = false;
      ws_copy_slot_release(c);
      /* Promote the staging temp.  This is the only destructive step, and
         every byte is already on the card by the time it runs. */
      (void)f_unlink(c->dav_put_target);
      if (f_rename(c->dav_put_tmppath, c->dav_put_target) != FR_OK) {
         copy_discard_temp(c);
         ws_fs_mutated();
         (void)ws_error(c, 500, "Internal Server Error",
                        "Could not finalize the copied file.");
         return;
      }
      c->dav_put_tmppath[0] = '\0';      /* renamed away: nothing to discard */
      /* As with PUT: the cache was invalidated when the COPY was parsed,
         but the destination only becomes real here. Invalidate again so a
         PROPFIND issued during the copy cannot leave stale size/mtime
         cached for the rest of the TTL. */
      ws_fs_mutated();
      if (dst_existed)
         mtp_fs_notify_object_changed(c->dav_put_target);
      else
         mtp_fs_notify_object_added(c->dav_put_target);
      (void)dav_move_copy_send_response(c, dst_existed);
   }
}

static bool route_dav_move_or_copy(ws_conn_t *c, const char *rawpath, bool is_move)
{
   char    src[WS_PATH_MAX];
   char    dst[WS_PATH_MAX];
   char    dest_hdr[WS_PATH_MAX + 32];
   char    over_hdr[8];

   ws_fs_mutated();

   bool    overwrite = true;
   FILINFO fno_src;
   bool    dst_existed;

   if (!dav_url_to_sdpath(rawpath, src, sizeof src))
      return ws_error(c, 400, "Bad Request", "Bad source path.");
   if (ws_private_path(src, true))
      return ws_error(c, 403, "Forbidden", "config_private: that holds Pi1MHz.cfg.");
   if (!ws_find_header(c->reqhdr, c->reqhdr_len, "Destination",
                       dest_hdr, sizeof dest_hdr))
      return ws_error(c, 400, "Bad Request", "Missing Destination header.");
   /* ws_find_header truncates silently; a Destination that did not fit would
      land the MOVE/COPY on a different, prefix-truncated path (the class
      be21a10 closed for the request target). */
   if (strlen(dest_hdr) + 2u > sizeof dest_hdr)
      return ws_error(c, 400, "Bad Request", "Destination too long.");
   if (!dav_destination_sdpath(dest_hdr, dst, sizeof dst))
      return ws_error(c, 400, "Bad Request", "Bad Destination path.");
   if (ws_find_header(c->reqhdr, c->reqhdr_len, "Overwrite",
                      over_hdr, sizeof over_hdr)) {
      overwrite = (over_hdr[0] == 'T' || over_hdr[0] == 't');
   }
   if (ws_is_root(src) || ws_is_root(dst))
      return ws_error(c, 403, "Forbidden", "Refusing to touch the root.");
   /* Either end: moving the image away from a started LUN is as bad as
      overwriting the one it is running from. */
   if (beeb_path_busy(src) || beeb_path_busy(dst))
      return ws_error(c, 423, "Locked", WS_BUSY_MSG);
   if (f_stat(src, &fno_src) != FR_OK)
      return ws_error(c, 404, "Not Found", "Source does not exist.");
   /* Same file both ends: RFC 4918 forbids it, and letting it through
      would unlink the destination - which IS the source - and then fail
      the rename, destroying the file outright. Case-insensitive because
      FAT is: "/A/x" and "/a/x" are one object. */
   if (ws_prefix_ci_str(src, dst) && ws_prefix_ci_str(dst, src))
      return ws_error(c, 403, "Forbidden",
                      "Source and destination are the same.");
   /* A folder into itself: f_rename would link it inside its own subtree,
      leaving it reachable from nowhere (RFC 4918 forbids it too). */
   if (ws_prefix_ci_str(dst, src) && dst[strlen(src)] == '/')
      return ws_error(c, 403, "Forbidden",
                      "The destination is inside the source.");

   {
      FILINFO fno_dst;
      dst_existed = f_stat(dst, &fno_dst) == FR_OK;
      if (dst_existed && !overwrite)
         return ws_error(c, 412, "Precondition Failed",
                         "Destination exists and Overwrite is F.");
      /* If the destination is itself a directory we cannot replace it
         via f_unlink + create-file; the unlink would refuse a non-
         empty dir and we would then emit a generic "Rename failed".
         Detect this up front and tell the client clearly so it can
         issue DELETE on the directory first or pick a different
         destination.  RFC 4918 §9.9.5 / §9.8.5 list this as a "MUST"
         consideration for both MOVE and COPY. */
      if (dst_existed && (fno_dst.fattrib & AM_DIR) != 0u)
         return ws_error(c, 409, "Conflict",
                         "Destination is a directory; remove it or "
                         "choose a different name first.");
   }
   if (is_move) {
      /* Only now, with every precondition passed: f_rename will not
         overwrite, so the destination has to go first. Failure here is
         uncommon (a read-only flag); the rename below surfaces the
         precise reason via its own error path. */
      if (dst_existed)
         (void)f_unlink(dst);
      FRESULT fr = f_rename(src, dst);
      if (fr != FR_OK)
         return ws_error(c, 500, "Internal Server Error", "Rename failed.");
      mtp_fs_notify_object_removed(src);
      if (dst_existed)
         mtp_fs_notify_object_changed(dst);
      else
         mtp_fs_notify_object_added(dst);
      return dav_move_copy_send_response(c, dst_existed);
   }

   /* COPY (per-tick).  Only one COPY may be active at a time so the
      per-tick bookkeeping stays a single global pointer.  A second
      COPY arriving while one is in flight gets 503 Service
      Unavailable - the client can retry once the first one is
      done.  The original implementation streamed src->dst
      synchronously inside this callback; on a 10 MB file that froze
      the cooperative poll loop (and the 1 MHz bus) for seconds.
      The per-tick version does one ~8 KB chunk per webserver_poll
      tick from ws_copy_step, so the worst case bus glitch is one
      f_read+f_write per chunk (~2 ms on a typical card). */
   if ((fno_src.fattrib & AM_DIR) != 0u)
      return ws_error(c, 501, "Not Implemented",
                      "Recursive collection COPY is not supported.");
   if (g_ws_active_copy != NULL)
      return ws_error(c, 503, "Service Unavailable",
                      "Another COPY is in progress; try again shortly.");
   if (f_open(&c->copy_src, src, FA_READ) != FR_OK)
      return ws_error(c, 500, "Internal Server Error",
                      "Could not open source.");
   c->copy_src_open = true;
   /* Stage into "<dst>.part" and rename at EOF, exactly as PUT and the
      multipart upload do.  Opening dst itself with FA_CREATE_ALWAYS
      truncated it up front, so ANY later failure - a read or write error, a
      dropped connection, the Beeb taking the LUN back - left a truncated
      file where the user's original had been.  Only the rename is
      destructive now, and it happens after the last byte is written. */
   {
      int tn = snprintf(c->dav_put_tmppath, sizeof c->dav_put_tmppath,
                        "%s.part", dst);
      if (tn <= 0 || (size_t)tn >= sizeof c->dav_put_tmppath) {
         f_close(&c->copy_src); c->copy_src_open = false;
         c->dav_put_tmppath[0] = '\0';
         return ws_error(c, 414, "URI Too Long",
                         "Destination path is too long for a temp copy.");
      }
   }
   if (f_open(&c->copy_dst, c->dav_put_tmppath,
              FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
      f_close(&c->copy_src); c->copy_src_open = false;
      c->dav_put_tmppath[0] = '\0';
      return ws_error(c, 500, "Internal Server Error",
                      "Could not create destination.");
   }
   c->copy_dst_open = true;
   c->copy_dst_existed = dst_existed;
   /* Stash the destination path for the completion-time MTP event.  PUT and
      COPY are mutually exclusive on a connection, so dav_put_target is idle
      here and reused rather than adding a second WS_PATH_MAX buffer. */
   strlcpy(c->dav_put_target, dst, sizeof c->dav_put_target);
   c->state = CONN_DAV_COPY;
   g_ws_active_copy = c;
   /* Hold the destination LUN for the whole transfer.  The staging temp
      means an abandoned COPY no longer damages the destination, but the
      lock+revoke pair is still the strongest interlock of the three write
      paths: it lets the SCSI side take the image back mid-copy instead of
      racing a re-check at rename time. */
   g_ws_copy_lun = filesystemLunFromHostPath(dst);
   filesystemHostLockLun(g_ws_copy_lun, true);
   return true;
}

/* LOCK / UNLOCK stubs.  We are technically a class-2 server: we return a
   well-formed lock response with a synthetic opaque-lock token so that
   Windows Explorer's WebDAV redirector keeps writing, but no state is
   actually retained.  Single-user device - faking it is safe. */
static bool route_dav_lock(ws_conn_t *c, const char *rawpath)
{
   char        sdpath[WS_PATH_MAX];
   char        depth_hdr[16];
   const char *depth_text = "infinity";
   FILINFO     fno;
   FIL         lf;
   bool        target_exists = false;
   bool        created_placeholder = false;
   int         status = 200;
   const char *stext = "OK";
   ws_strbuf_t body;
   char        token[48];
   uint32_t    a, b;

   if (!dav_url_to_sdpath(rawpath, sdpath, sizeof sdpath))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");
   target_exists = (f_stat(sdpath, &fno) == FR_OK);
   if (!target_exists) {
      /* Windows Explorer follows LOCK with PROPFIND on the same URL and
         expects that resource lookup to succeed before it proceeds to PUT.
         Emulate lock-null creation by materializing an empty placeholder
         file now; the subsequent PUT atomically overwrites it. */
      if (f_open(&lf, sdpath, FA_CREATE_NEW | FA_WRITE) != FR_OK)
         return ws_error(c, 409, "Conflict",
                         "Cannot lock target (missing parent folder?).");
      if (f_close(&lf) != FR_OK)
         return ws_error(c, 500, "Internal Server Error",
                         "Could not finalize lock target.");
      ws_propfind_cache_invalidate();        /* our own child cache */
      mtp_fs_notify_object_added(sdpath);     /* MTP cache + host event */
      created_placeholder = true;
      target_exists = true;
      /* RFC allows 201 for lock-null creation, but some Windows
         MiniRedirector builds are stricter and only proceed cleanly
         when LOCK replies 200.  Keep 200 for compatibility. */
      status = 200;
      stext  = "OK";
   }

   if (ws_find_header(c->reqhdr, c->reqhdr_len, "Depth",
                      depth_hdr, sizeof depth_hdr)) {
      if (strcmp(depth_hdr, "0") == 0)
         depth_text = "0";
      else
         depth_text = "infinity";
   }

   /* Real lock state is not persisted (the chip is single-user), but
      the token still wants to be unguessable so a client that uses
      it in If: headers doesn't trivially collide with a different
      session.  Mix the digest secret's RNG words and a bumped counter
      into the system timer. */
   ws_digest_refresh_nonce();   /* ensures g_ws_nonce_secret is set */
   ++g_ws_nonce_counter;
   a = RPI_GetSystemTime() ^ g_ws_nonce_secret[0];
   b = g_ws_nonce_counter ^ g_ws_nonce_secret[1];
   snprintf(token, sizeof token,
            "opaquelocktoken:%08lx-%08lx",
            (unsigned long)a, (unsigned long)b);

   sb_init(&body);
   sb_puts(&body,
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
      "<D:locktype><D:write/></D:locktype>"
      "<D:lockscope><D:exclusive/></D:lockscope>"
      "<D:depth>");
   sb_puts(&body, depth_text);
   sb_puts(&body,
      "</D:depth>"
      "<D:owner><D:href>Pi1MHz</D:href></D:owner>"
      "<D:timeout>Second-3600</D:timeout>"
      "<D:locktoken><D:href>");
   sb_html(&body, token);
   {
      ws_strbuf_t lockurl;
      sb_init(&lockurl);
      dav_append_url_path(&lockurl, sdpath, false);
      sb_puts(&body,
         "</D:href></D:locktoken>"
         "<D:lockroot><D:href>");
      if (lockurl.data != NULL)
         sb_html(&body, lockurl.data);
      sb_free(&lockurl);
   }
   sb_puts(&body,
      "</D:href></D:lockroot>"
      "</D:activelock></D:lockdiscovery></D:prop>");
   if (body.failed) { sb_free(&body); return ws_oom(c); }

   {
      ws_strbuf_t r;
      sb_init(&r);
      sb_printf(&r,
                "HTTP/1.1 %d %s\r\n"
                "Lock-Token: <%s>\r\n"
                "Timeout: Second-3600\r\n"
                "DAV: 1, 2\r\n"
                "Content-Type: application/xml; charset=\"utf-8\"\r\n"
                "Content-Length: %lu\r\n"
                "%s"
                "\r\n",
                status, stext, token, (unsigned long)body.len,
                ws_connection_hdr(c));
      sb_write(&r, body.data, body.len);
      sb_free(&body);
      if (r.failed) { sb_free(&r); return ws_oom(c); }
      if (wifi_debug_enabled())
         wifi_debug_printf("LOCK target='%s' existed=%u created=%u -> %d %s\n",
                           sdpath,
                           created_placeholder ? 0u : 1u,
                           created_placeholder ? 1u : 0u,
                           status, stext);
      free(c->out); c->out = r.data; c->out_len = r.len;
      c->out_sent = 0u; c->bytes_queued = 0u; c->bytes_acked = 0u;
      c->state = CONN_SEND_MEM;
      conn_pump(c);
   }
   return true;
}

static bool route_dav_unlock(ws_conn_t *c)
{
   ws_strbuf_t r;
   sb_init(&r);
   sb_printf(&r,
             "HTTP/1.1 204 No Content\r\n"
             "Content-Length: 0\r\n"
             "%s"
             "\r\n",
             ws_connection_hdr(c));
   return ws_install_response(c, &r, CONN_SEND_MEM);
}

/* PROPPATCH.  Windows Explorer's MiniRedirector issues PROPPATCH around
   the PUT to set Win32CreationTime / Win32LastModifiedTime /
   Win32LastAccessTime / Win32FileAttributes - it uses these to preserve
   the source file's timestamps on the uploaded copy.  If the server
   returns 405 Method Not Allowed (as we used to before this route
   existed), MiniRedirector treats the entire upload as failed and rolls
   back by issuing DELETE on the target, even though the PUT itself would
   have succeeded.  Symptom: a one-segment PUT goes out, the body never
   follows, the target file is then DELETEd - exactly the "transfer stops
   after one byte, file gone" report from the trace.

   Only Win32LastModifiedTime is acted on: route_dav_proppatch scans the
   XML body for it (dav_apply_win32_mtime; a body split across segments
   is captured by conn_consume's drain) and stamps it with f_utime.  Every
   other property is accepted without being stored, which RFC 4918 §9.2
   permits, and the reply is 207 Multi-Status with a single 200 OK
   propstat - it does not enumerate the properties, and a generic "all
   OK" is enough to satisfy Windows. */
/* Length-bounded substring search: the request body in c->reqhdr is not
   NUL-terminated, so strstr() can't be used on it. */
static const char *dav_memfind(const char *hay, size_t hay_len,
                               const char *needle)
{
   size_t nlen = strlen(needle);
   size_t i;
   if (nlen == 0u || hay_len < nlen)
      return NULL;
   for (i = 0u; i + nlen <= hay_len; ++i)
      if (memcmp(hay + i, needle, nlen) == 0)
         return hay + i;
   return NULL;
}

/* Parse an RFC1123 HTTP-date ("Wed, 22 Jul 2026 09:00:00 GMT") into the
   FAT-packed date/time words FatFs uses.  Windows Explorer sends the file's
   modification time in this format via PROPPATCH.  The weekday prefix and
   the GMT suffix are ignored (FAT timestamps are timezone-naive and Windows
   always sends GMT).  Returns false on any malformed field. */
static bool dav_parse_http_date(const char *s, size_t len,
                                uint16_t *fdate, uint16_t *ftime)
{
   static const char months[12][4] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
   char         buf[40];
   size_t       n = (len < sizeof buf - 1u) ? len : sizeof buf - 1u;
   const char  *p;
   const char  *comma;
   unsigned     day = 0u, year = 0u, hh = 0u, mm = 0u, ss = 0u, month = 0u;
   unsigned     i;

   memcpy(buf, s, n);
   buf[n] = '\0';

   p = buf;
   comma = strchr(buf, ',');            /* skip the "Wed, " weekday prefix */
   if (comma != NULL)
      p = comma + 1;
   while (*p == ' ') ++p;

   if (*p < '0' || *p > '9') return false;
   while (*p >= '0' && *p <= '9') day = day * 10u + (unsigned)(*p++ - '0');
   while (*p == ' ') ++p;

   for (i = 0u; i < 12u; ++i)
      if (strncmp(p, months[i], 3) == 0) { month = i + 1u; break; }
   if (month == 0u) return false;
   p += 3;
   while (*p == ' ') ++p;

   if (*p < '0' || *p > '9') return false;
   while (*p >= '0' && *p <= '9') year = year * 10u + (unsigned)(*p++ - '0');
   while (*p == ' ') ++p;

   if (*p < '0' || *p > '9') return false;
   while (*p >= '0' && *p <= '9') hh = hh * 10u + (unsigned)(*p++ - '0');
   if (*p++ != ':') return false;
   while (*p >= '0' && *p <= '9') mm = mm * 10u + (unsigned)(*p++ - '0');
   if (*p++ != ':') return false;
   while (*p >= '0' && *p <= '9') ss = ss * 10u + (unsigned)(*p++ - '0');

   if (year < 1980u || year > 2107u || day < 1u || day > 31u
       || hh > 23u || mm > 59u || ss > 59u)
      return false;

   *fdate = (uint16_t)(((year - 1980u) << 9) | (month << 5) | day);
   *ftime = (uint16_t)((hh << 11) | (mm << 5) | (ss / 2u));
   return true;
}

/* Best-effort: locate <*:Win32LastModifiedTime>RFC1123-date</...> in a
   PROPPATCH body and stamp it onto the FAT directory entry (converting the
   GMT the client sends to the local time the entry holds).  Shared by the
   in-segment fast path and the split-segment capture path.  A missing or
   unparseable value just leaves the file's existing date untouched. */
static void dav_apply_win32_mtime(const char *sdpath,
                                  const char *body, size_t blen)
{
   const char *tag = dav_memfind(body, blen, "Win32LastModifiedTime>");
   const char *val;
   size_t      rem, j;

   if (tag == NULL)
      return;
   val = tag + (sizeof "Win32LastModifiedTime>" - 1u);
   rem = blen - (size_t)(val - body);
   for (j = 0u; j < rem; ++j) {
      if (val[j] == '<') {
         FILINFO  fno;
         uint16_t fdate, ftime;
         if (dav_parse_http_date(val, j, &fdate, &ftime)) {
            /* Client sends GMT; the FAT entry holds local time. */
            fat_shift_minutes(&fdate, &ftime, ws_utc_offset_minutes());
            fno.fdate = fdate;
            fno.ftime = ftime;
            (void)f_utime(sdpath, &fno);   /* best-effort */
         }
         return;
      }
   }
}

static bool route_dav_proppatch(ws_conn_t *c, const char *rawpath, int body_at)
{
   char        sdpath[WS_PATH_MAX];
   ws_strbuf_t b;
   ws_strbuf_t url;
   size_t      already;

   if (!dav_url_to_sdpath(rawpath, sdpath, sizeof sdpath))
      return ws_error(c, 400, "Bad Request", "That path is not allowed.");

   /* Windows Explorer supplies the file's real modification time here, as a
      <*:Win32LastModifiedTime> RFC1123 date sent after the content PUT.  This
      device has no RTC (FatFs runs FF_FS_NORTC, so every file is created with
      a fixed date), so persisting Explorer's value into the FAT directory
      entry with f_utime is the only way a copied file ends up with the right
      timestamp - and PROPFIND already reads fdate/ftime back, so directory
      listings then show it.

      The body often arrives in a LATER TCP segment than the headers (which
      the keep-alive drain block flagged by setting drain_remaining > 0).
      When it does, stash the target and the bytes present so far in dl_buf
      (idle during PROPPATCH) and let conn_consume's drain loop append the
      rest, stamping the date once the full body is in.  When the whole body
      is already here, stamp it immediately. */
   already = ((size_t)body_at < c->reqhdr_len)
           ? (c->reqhdr_len - (size_t)body_at) : 0u;
   if (c->drain_remaining == 0u) {
      if (already > 0u)
         dav_apply_win32_mtime(sdpath, c->reqhdr + body_at, already);
   } else {
      size_t n = (already < WS_FILE_CHUNK) ? already : WS_FILE_CHUNK;
      memcpy(c->dl_buf, c->reqhdr + body_at, n);
      c->pp_buf_len = n;
      c->pp_capture = true;
      strlcpy(c->pp_path, sdpath, sizeof c->pp_path);
   }

   sb_init(&b);
   sb_puts(&b,
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<D:multistatus xmlns:D=\"DAV:\">"
      "<D:response><D:href>");
   sb_init(&url);
   dav_append_url_path(&url, sdpath, false);
   if (url.data != NULL)
      sb_html(&b, url.data);
   sb_free(&url);
   sb_puts(&b,
      "</D:href><D:propstat>"
      "<D:prop/>"
      "<D:status>HTTP/1.1 200 OK</D:status>"
      "</D:propstat></D:response></D:multistatus>");

   if (b.failed) {
      sb_free(&b);
      return ws_oom(c);
   }

   {
      ws_strbuf_t r;
      sb_init(&r);
      sb_printf(&r,
                "HTTP/1.1 207 Multi-Status\r\n"
                "Content-Type: application/xml; charset=\"utf-8\"\r\n"
                "Content-Length: %lu\r\n"
                "%s"
                "\r\n",
                (unsigned long)b.len, ws_connection_hdr(c));
      sb_write(&r, b.data, b.len);
      sb_free(&b);

      if (r.failed) {
         sb_free(&r);
         return ws_oom(c);
      }
      free(c->out);
      c->out = r.data;
      c->out_len = r.len;
      c->out_sent = 0u;
      c->bytes_queued = 0u;
      c->bytes_acked = 0u;
      c->state = CONN_SEND_MEM;
      conn_pump(c);
   }
   return true;
}

/* GET fallback for paths that don't match a management route: try to
   serve the URL path as an SD file (the same view a WebDAV-mounted
   client gets).  Returns false if the path isn't a regular file - the
   caller then sends 404. */
/* Returns true after queuing a response (success OR a 405 we
   emitted ourselves); false if the path is unparseable, root, or
   doesn't exist - in which case the caller emits the catch-all 404.
   Distinguishing "exists but is a collection" lets us return the
   RFC-compliant 405 ("GET on a collection is not allowed; try
   PROPFIND") rather than misleadingly claiming the URL doesn't
   exist. */
static bool route_dav_get_file(ws_conn_t *c, const char *rawpath)
{
   char    sdpath[WS_PATH_MAX];
   FILINFO fno;

   if (!dav_url_to_sdpath(rawpath, sdpath, sizeof sdpath))
      return false;
   if (ws_is_root(sdpath))
      return false;
   /* As in route_files_get: the open is the regular-file test, so a real
      file costs one directory walk instead of two. */
   if (f_open(&c->dl_file, sdpath, FA_READ) == FR_OK) {
      c->dl_open = true;
      return start_download(c, sdpath);
   }
   if (f_stat(sdpath, &fno) != FR_OK)
      return false;
   if ((fno.fattrib & AM_DIR) != 0u)
      return ws_method_not_allowed(c,
                                   "OPTIONS, PROPFIND, PROPPATCH",
                                   "GET on a collection is not supported; use PROPFIND.");

   return false;
}

/* ------------------------------------------------------------------ */
/* Request dispatch                                                    */
/* ------------------------------------------------------------------ */

/* Method-string → method type bucket.  Used by the digest check (HEAD
   is treated as GET for hash purposes per RFC) and the dispatcher. */
static bool ws_method_is(const char *method, const char *want)
{
   return strcmp(method, want) == 0;
}

static bool process_request(ws_conn_t *c, int body_at)
{
   char  method[12];
   char  rawpath[WS_PATH_MAX];
   char *query;

   if (!ws_parse_request_line(c->reqhdr, method, sizeof method,
                              rawpath, sizeof rawpath))
      return ws_error(c, 400, "Bad Request", "The request was malformed.");

   /* HEAD is dispatched to the same GET handlers; conn_pump consults
      is_head to suppress the body while still sending the headers
      (and their Content-Length / Content-Type / etc.). */
   c->is_head = (strcmp(method, "HEAD") == 0);

   /* HTTP/1.1 keep-alive negotiation.  Default for HTTP/1.1 is keep-
      alive unless the request says "Connection: close"; default for
      HTTP/1.0 is close unless the request says "Connection: Keep-
      Alive".  The request line is the first line of c->reqhdr and
      always ends in " HTTP/<version>\r\n", so a strstr over the
      first line tells us which.  ws_strcasestr handles the case-
      insensitive Connection value (Windows uses "Keep-Alive"). */
   {
      bool is_http_11;
      char conn_hdr[32] = "";
      bool client_wants_close;
      bool client_wants_keep;
      const char *first_line_end = strchr(c->reqhdr, '\n');
      size_t first_line_len = (first_line_end != NULL)
                            ? (size_t)(first_line_end - c->reqhdr)
                            : c->reqhdr_len;
      /* strchr stopped at the '\n', so first_line_len still counts the
         CR of the CRLF terminator.  Drop it: otherwise the last eight
         bytes are "TTP/1.1\r", the test below never matches, and
         keep-alive is silently disabled for every compliant client -
         HTTP/1.1 peers rely on it being the default and do not send an
         explicit "Connection: keep-alive". */
      if (first_line_len > 0u && c->reqhdr[first_line_len - 1u] == '\r')
         --first_line_len;
      is_http_11 = (first_line_len >= 8u
                    && memcmp(c->reqhdr + first_line_len - 8u,
                              "HTTP/1.1", 8u) == 0);
      (void)ws_find_header(c->reqhdr, c->reqhdr_len, "Connection",
                           conn_hdr, sizeof conn_hdr);
      client_wants_close = (ws_strcasestr(conn_hdr, "close") != NULL);
      client_wants_keep  = (ws_strcasestr(conn_hdr, "keep-alive") != NULL);
      c->keep_alive = is_http_11 ? !client_wants_close
                                 : client_wants_keep;
      /* Enforce the per-connection request cap so a misbehaving peer
         cannot pin a TCP slot.  The +1 lands on the cap when the
         response we are about to queue is the last allowed one. */
      ++c->request_count;
      if (c->request_count >= WS_KEEP_ALIVE_MAX_REQUESTS)
         c->keep_alive = false;
   }

   /* Keep-alive + an unconsumed request body = connection desync.  Only PUT
      and POST consume their bodies; every other verb (PROPFIND, PROPPATCH,
      LOCK, MKCOL, ...) queues a response and never reads the XML body.  When
      that body is fully present in this segment it is harmlessly discarded at
      reset, but when it arrives in a LATER TCP segment - which Windows
      Explorer's redirector does routinely, sending headers and body as
      separate segments - the leftover bytes would be parsed as the next
      request line and desync the reused connection.  curl packs headers+body
      into one segment so it never trips this, which is why the full DAV write
      sequence completes over curl yet Explorer stalled after LOCK.

      Fix: record how many body bytes still trail so conn_consume can DRAIN
      (discard) them before parsing the next request.  This keeps the
      connection alive - a reconnect per body-bearing verb is what made the
      copy pause at ~97% (each reconnect risks the multi-second SYN-loss
      latency).  A body too large to drain sanely, or a chunked body whose
      length we can't size up-front, falls back to closing the connection. */
   if (c->keep_alive
       && c->drain_remaining == 0u
       && !ws_method_is(method, "PUT")
       && !ws_method_is(method, "POST")) {
      char te_hdr[32] = "";
      char cl_hdr[24];
      /* Bytes of this segment sitting past the header. They are this
         request's body up to Content-Length; anything beyond that is the
         start of a PIPELINED request, which we do not buffer. */
      size_t already = ((size_t)body_at < c->reqhdr_len)
                     ? (c->reqhdr_len - (size_t)body_at) : 0u;

      if (ws_find_header(c->reqhdr, c->reqhdr_len, "Transfer-Encoding",
                         te_hdr, sizeof te_hdr)
          && (ws_strcasestr(te_hdr, "chunked") != NULL
              || strlen(te_hdr) + 2u > sizeof te_hdr)) {   /* truncated: cannot be sure */
         c->keep_alive = false;                 /* can't size a chunked drain */
      } else if (ws_find_header(c->reqhdr, c->reqhdr_len, "Content-Length",
                                cl_hdr, sizeof cl_hdr)) {
         uint32_t cl = 0u;
         bool     cl_ok = strlen(cl_hdr) + 2u <= sizeof cl_hdr;   /* a truncated value is not a length */
         const char *p;
         for (p = cl_hdr; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9') { cl_ok = false; break; }
            /* same wrap guard as the PUT parser: 4294967296 must not read as 0 */
            if (cl > (UINT32_C(0x7FFFFFFF) - 9u) / 10u) { cl_ok = false; break; }
            cl = cl * 10u + (uint32_t)(*p - '0');
         }
         if (!cl_ok || cl > WS_DRAIN_MAX_BYTES)
            c->keep_alive = false;              /* unparseable / absurd length */
         else if (cl > already)
            c->drain_remaining = cl - (uint32_t)already;
         else if (already > cl)
            c->pipelined_bytes_dropped = true;  /* body complete, more follows */
      } else if (already > 0u) {
         /* No body declared, so every trailing byte is a pipelined request.
            This is the case the existing flag did not cover: it is only set
            when the extra bytes arrive in a LATER segment, but a client that
            pipelines sends both requests together, so they land in the same
            segment as the first header and were dropped silently. The
            connection then stayed kept-alive with nothing to answer, and the
            client waited out the ~30s poll limit. Flagging it here makes the
            response completion close instead, so the client retries at once. */
         c->pipelined_bytes_dropped = true;
      }
   }

   /* PUT and POST read their own bodies, so they are not drained above.
      Note whether any of the body is still to come: if the request is
      answered before its handler takes it, ws_body_unread closes the
      connection rather than parse that body as the next request.  A
      Transfer-Encoding body, or a length that will not parse, counts as
      still to come. */
   c->req_body_pending = false;
   if (ws_method_is(method, "PUT") || ws_method_is(method, "POST")) {
      char   cl_hdr[24];
      char   te_hdr[32];
      size_t already = ((size_t)body_at < c->reqhdr_len)
                     ? (c->reqhdr_len - (size_t)body_at) : 0u;

      if (ws_find_header(c->reqhdr, c->reqhdr_len, "Transfer-Encoding",
                         te_hdr, sizeof te_hdr)) {
         c->req_body_pending = true;
      } else if (ws_find_header(c->reqhdr, c->reqhdr_len, "Content-Length",
                                cl_hdr, sizeof cl_hdr)) {
         uint32_t cl = 0u;
         const char *p;
         c->req_body_pending = (cl_hdr[0] == '\0'
                                || strlen(cl_hdr) + 2u > sizeof cl_hdr);
         for (p = cl_hdr; !c->req_body_pending && *p != '\0'; ++p) {
            if (*p < '0' || *p > '9'
                || cl > (UINT32_C(0x7FFFFFFF) - 9u) / 10u)
               c->req_body_pending = true;
            else
               cl = cl * 10u + (uint32_t)(*p - '0');
         }
         if (cl > already)
            c->req_body_pending = true;
      }
   }

   query = strchr(rawpath, '?');
   if (query != NULL)
      *query = '\0';

   if (wifi_debug_enabled())
      wifi_debug_printf("REQ %s %s\n", method, rawpath);

   /* Request forgery (ws_forgery_refused).  Ahead of the digest check,
      because a browser attaches its cached credentials to a forged request
      too.  The name default matches netname.c's. */
   {
      const wifi_config_t *cfg = wifi_get_config();
      char                 my_ip[16];

      ws_ip_str(netif_ip4_addr(&wifi_lwip_get_context()->netif),
                my_ip, sizeof my_ip);
      if (ws_forgery_refused(method, rawpath, c->reqhdr, (size_t)body_at,
                             my_ip,
                             (cfg != NULL && cfg->hostname[0] != '\0')
                                ? cfg->hostname : "Pi1MHz")) {
         /* Closed after the 403, since a PUT or POST body behind it is
            never read.  A client still sending that body may see a
            connection reset instead of the 403 text: lwIP answers data
            arriving after tcp_close with a RST. */
         c->keep_alive = false;
         return ws_error(c, 403, "Forbidden", WS_CROSS_SITE_MSG);
      }
   }

   /* Digest auth.  When configured, every route requires a valid
      Authorization header.  OPTIONS is intentionally NOT exempt - the
      WebDAV client sends it after authenticating, and exempting it
      makes the realm appear to disagree on later requests. */
   if (ws_digest_enabled()) {
      ws_auth_status_t a = ws_digest_verify(method, rawpath,
                                            (query != NULL) ? query + 1 : NULL,
                                            c->reqhdr, c->reqhdr_len);
      if (a == WS_AUTH_REQUIRED || a == WS_AUTH_STALE) {
         /* Windows Explorer's MiniRedirector quirk: a PUT that
            carries Expect: 100-continue + a non-zero body and gets
            a 401 reply BEFORE the 100 Continue handshake is treated
            as a fatal failure - the client cancels the request and
            never retries with credentials, even though every other
            verb (HEAD, PROPFIND, PROPPATCH, LOCK) cleanly retries.
            Symptom: only one REQ PUT line in the trace, immediately
            followed by REQ DELETE rollback.

            Workaround: when the unauthenticated request is a body-
            bearing PUT with Expect: 100-continue, send the 100
            response so MiniRedirector ships the body, drain those
            bytes into nowhere (no temp file, nothing is written to
            the SD card), and only then send the 401 challenge.  The
            challenge goes out on the connection's ordinary keep-alive
            terms - it is not closed - and the client resends the PUT
            with the digest credentials.  The body has to be sent twice
            on the wire but the upload completes - which is the entire
            point.

            Capped at WS_DRAIN_MAX_BYTES so an attacker on the LAN
            can't make us spin reading an arbitrary-size unauthed
            body. */
         if (ws_method_is(method, "PUT")) {
            char cl_hdr[24];
            char ex_hdr[32] = "";
            char te_hdr2[32] = "";
            bool chunked = ws_find_header(c->reqhdr, c->reqhdr_len,
                                          "Transfer-Encoding", te_hdr2,
                                          sizeof te_hdr2)
                         && (ws_strcasestr(te_hdr2, "chunked") != NULL
                             || strlen(te_hdr2) + 2u > sizeof te_hdr2);  /* truncated: cannot be sure */
            bool have_cl = ws_find_header(c->reqhdr, c->reqhdr_len,
                                          "Content-Length", cl_hdr,
                                          sizeof cl_hdr);
            uint32_t cl = 0u;
            bool cl_ok = have_cl && strlen(cl_hdr) + 2u <= sizeof cl_hdr;
            const char *p;
            for (p = cl_hdr; have_cl && *p != '\0'; ++p) {
               if (*p < '0' || *p > '9') { cl_ok = false; break; }
               if (cl > (UINT32_C(0x7FFFFFFF) - 9u) / 10u) { cl_ok = false; break; }
               cl = cl * 10u + (uint32_t)(*p - '0');
            }
            /* A chunked body has no Content-Length to size the drain
               up-front (cl_ok/cl are meaningless then); the cumulative
               dav_chunk_drained cap in dav_put_consume_chunked takes
               over that job instead. */
            if (chunked || (cl_ok && cl > 0u && cl <= WS_DRAIN_MAX_BYTES)) {
               /* Whether or not the client sent Expect: 100-continue,
                  MiniRedirector treats an immediate 401 on a body-
                  bearing PUT as fatal.  Send the 100 Continue only
                  when the client actually asked for it - sending an
                  unsolicited 100 to a HTTP/1.0-style client may
                  confuse its parser.  Then accept and discard the
                  full body (Content-Length- or chunk-delimited), and
                  only then return the 401 so the client's next
                  connection retries cleanly with credentials. */
               bool has_expect;
               size_t already;
               (void)ws_find_header(c->reqhdr, c->reqhdr_len, "Expect",
                                    ex_hdr, sizeof ex_hdr);
               has_expect = (ex_hdr[0] != '\0'
                             && ws_strcasestr(ex_hdr, "100-continue") != NULL);
               already = ((size_t)body_at < c->reqhdr_len)
                       ? (c->reqhdr_len - (size_t)body_at) : 0u;
               if (has_expect && c->pcb != NULL) {
                  static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                  (void)tcp_write(c->pcb, cont,
                                  (u16_t)(sizeof cont - 1u),
                                  TCP_WRITE_FLAG_COPY);
                  (void)tcp_output(c->pcb);
               }
               c->dav_put_open      = false;
               c->dav_put_draining  = true;
               c->dav_put_chunked   = chunked;
               c->state             = CONN_RECV_DAV_PUT;
               if (chunked) {
                  c->dav_chunk_state     = DAV_CHUNK_SIZE;
                  c->dav_chunk_remaining = 0u;
                  c->dav_chunk_linelen   = 0u;
                  c->dav_chunk_drained   = 0u;
               } else {
                  c->dav_remaining = cl;
               }
               if (already > 0u)
                  return chunked
                       ? dav_put_consume_chunked(c,
                                                 (const uint8_t *)c->reqhdr + body_at,
                                        already, NULL)
                       : dav_put_consume(c,
                                         (const uint8_t *)c->reqhdr + body_at,
                                         already);
               return true;
            }
         }
         return ws_send_auth_challenge(c, a == WS_AUTH_STALE);
      }
      /* WS_AUTH_OK - fall through */
   }

   /* WebDAV verbs (RFC 4918 + LOCK stubs).  These take precedence over
      the legacy GET/POST handlers so the WebDAV mount covers the
      whole URL space; the management routes below only fire for the
      handful of GET / POST paths they own. */
   if (ws_method_is(method, "OPTIONS"))
      return route_dav_options(c);
   if (ws_method_is(method, "PROPFIND"))
      return route_dav_propfind(c, rawpath, body_at);
   if (ws_method_is(method, "PROPPATCH"))
      return route_dav_proppatch(c, rawpath, body_at);
   if (ws_method_is(method, "PUT"))
      return route_dav_put(c, rawpath, body_at,
                           (query != NULL) ? query + 1 : NULL);
   if (ws_method_is(method, "DELETE"))
      return route_dav_delete(c, rawpath);
   if (ws_method_is(method, "MKCOL"))
      return route_dav_mkcol(c, rawpath);
   if (ws_method_is(method, "MOVE"))
      return route_dav_move_or_copy(c, rawpath, true);
   if (ws_method_is(method, "COPY"))
      return route_dav_move_or_copy(c, rawpath, false);
   if (ws_method_is(method, "LOCK"))
      return route_dav_lock(c, rawpath);
   if (ws_method_is(method, "UNLOCK"))
      return route_dav_unlock(c);

   if (ws_method_is(method, "GET") || ws_method_is(method, "HEAD")) {
      if (strcmp(rawpath, "/") == 0)
         return route_home(c);
      if (strcmp(rawpath, "/fcodes") == 0)
         return route_fcodes(c);
      if (strcmp(rawpath, "/vdulog") == 0)
         return route_vdulog(c);
      if (strcmp(rawpath, "/status") == 0)
         return route_status(c);
      if (strcmp(rawpath, "/edid") == 0)
         return route_edid(c);
      if (strcmp(rawpath, "/bench.bin") == 0)
         return route_bench(c);
#ifdef DEBUG
      if (strcmp(rawpath, "/udpblast") == 0)     /* gated above, as a write */
         return route_udpblast(c, (query != NULL) ? query + 1 : NULL);
#endif
      if (strcmp(rawpath, "/aun") == 0)
         return route_aun(c);
      if (strcmp(rawpath, "/bbc") == 0 || ws_prefix("/bbc/", rawpath))
         return route_bbc(c, false, rawpath, query, body_at);
      if (strcmp(rawpath, "/probe") == 0)
         return route_probe(c);
      if (strcmp(rawpath, "/framebuffer") == 0)
         return route_framebuffer(c);
      if (strcmp(rawpath, "/framebuffer.bmp") == 0)
         return route_framebuffer_bmp(c);
      if (strcmp(rawpath, "/audio.wav") == 0)
         return route_audio_wav(c);
      if (strcmp(rawpath, "/reboot") == 0)
         return route_reboot_confirm(c);
      if (strcmp(rawpath, "/files") == 0 || ws_prefix("/files/", rawpath))
         return route_files_get(c, rawpath);
      /* Fallback: serve the URL path as an SD file (the WebDAV "/"
         mount view).  If the path doesn't resolve to a regular file,
         this returns false and we 404. */
      if (route_dav_get_file(c, rawpath))
         return true;
      return ws_error(c, 404, "Not Found", "No such page.");
   }

   if (ws_method_is(method, "POST")) {
      if (strcmp(rawpath, "/reboot") == 0)
         return route_reboot_do(c);
      if (ws_prefix("/bbc/", rawpath))
         return route_bbc(c, true, rawpath, query, body_at);
      if (strcmp(rawpath, "/files") == 0 || ws_prefix("/files/", rawpath))
         return route_upload(c, rawpath, body_at);
      return ws_error(c, 404, "Not Found", "No such page.");
   }

   return ws_method_not_allowed(c,
                                "OPTIONS, GET, HEAD, PUT, DELETE, COPY, "
                                "MOVE, MKCOL, PROPFIND, PROPPATCH, LOCK, "
                                "UNLOCK, POST",
                                "Unsupported method.");
}

static bool conn_consume(ws_conn_t *c, const uint8_t *data, size_t len)
{
   size_t pos = 0u;

   while (pos < len) {
      /* Discard any still-trailing body of a body-bearing verb whose handler
         did not consume it (see the drain_remaining note in process_request).
         Done before the state dispatch because these bytes may arrive while
         the response is still in flight (CONN_SEND_MEM) or after the
         connection has reset for the next request (CONN_RECV_HEADER); in both
         cases they are body, not a new request. */
      if (c->drain_remaining > 0u) {
         size_t avail = len - pos;
         size_t d     = (avail < c->drain_remaining) ? avail
                                                     : c->drain_remaining;
         /* A split-segment PROPPATCH body is being drained: capture it into
            dl_buf (up to its size) so the trailing Win32LastModifiedTime can
            still be parsed once the whole body has arrived (see
            route_dav_proppatch).  Overflow past dl_buf is dropped - the date
            tag sits near the start of the body, well inside 8 KB. */
         if (c->pp_capture && c->pp_buf_len < WS_FILE_CHUNK) {
            size_t space = WS_FILE_CHUNK - c->pp_buf_len;
            size_t cap   = (d < space) ? d : space;
            memcpy(c->dl_buf + c->pp_buf_len, data + pos, cap);
            c->pp_buf_len += cap;
         }
         pos += d;
         c->drain_remaining -= (uint32_t)d;
         if (c->drain_remaining == 0u && c->pp_capture) {
            dav_apply_win32_mtime(c->pp_path, (const char *)c->dl_buf,
                                  c->pp_buf_len);
            c->pp_capture = false;
            c->pp_buf_len = 0u;
         }
         continue;
      }
      if (c->state == CONN_RECV_HEADER) {
         size_t space = WS_HEADER_MAX - c->reqhdr_len;
         size_t take  = len - pos;
         int    body_at;

         if (take > space)
            take = space;
         memcpy(c->reqhdr + c->reqhdr_len, data + pos, take);
         c->reqhdr_len += take;
         pos += take;
         c->reqhdr[c->reqhdr_len] = '\0';

         body_at = ws_find_header_end(c->reqhdr, c->reqhdr_len);
         if (body_at >= 0) {
            if (!process_request(c, body_at))
               return false;
            /* loop continues; any remaining bytes go to the new state */
         } else if (c->reqhdr_len >= WS_HEADER_MAX) {
            return ws_error(c, 431, "Request Header Fields Too Large",
                            "The request header is too large.");
         } else {
            return true;          /* wait for more header data */
         }
      } else if (c->state == CONN_RECV_BBC) {
         pos += bbc_body_take(c, data + pos, len - pos);
         if (c->bbc_have == c->bbc_need && !bbc_body_done(c))
            return false;
      } else if (c->state == CONN_RECV_UPLOAD) {
         if (!upload_consume(c, data + pos, len - pos))
            return false;
         pos = len;
      } else if (c->state == CONN_RECV_DAV_PUT) {
         if (c->dav_put_chunked) {
            size_t consumed = 0u;
            if (!dav_put_consume_chunked(c, data + pos, len - pos, &consumed))
               return false;
            pos += consumed;
         } else {
            size_t rem = len - pos;
            size_t take = (rem < c->dav_remaining) ? rem : c->dav_remaining;
            /* dav_remaining == 0 here means the body is fully received but
               more bytes are still in this segment: they belong to the next
               (pipelined) request, which we do not buffer.  Without this
               guard take would be 0, pos would never advance, and the
               while (pos < len) loop would spin forever inside the lwIP
               TCP callback - a hard lockup of the cooperative main loop.
               Baseline's unconditional pos = len avoided this; restore that
               safety by dropping the pipelined tail. */
            if (take == 0u) {
               c->pipelined_bytes_dropped = true;
               return true;
            }
            if (!dav_put_consume(c, data + pos, take))
               return false;
            pos += take;
         }
      } else {
         /* CONN_SEND_*: a pipelined request we do not buffer.  Remember
            the drop so the response completion closes the connection -
            the client then retries immediately instead of waiting on a
            kept-alive socket that will never answer. */
         if (pos < len)
            c->pipelined_bytes_dropped = true;
         return true;
      }
   }
   return true;
}

/* ------------------------------------------------------------------ */
/* lwIP callbacks                                                      */
/* ------------------------------------------------------------------ */

static err_t ws_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p,
                     err_t err)
{
   ws_conn_t   *c = (ws_conn_t *)arg;
   const struct pbuf *q;
   bool         alive = true;

   if (c == NULL) {
      if (p != NULL)
         pbuf_free(p);
      return ERR_OK;
   }

   if (err != ERR_OK) {
      if (p != NULL)
         pbuf_free(p);
      (void)conn_close(c, true);
      return ERR_ABRT;
   }

   ws_note_io();

   if (p == NULL) {
      /* the remote end closed the connection.  If tcp_close fails it
         falls back to tcp_abort; lwIP then requires ERR_ABRT from this
         callback or it will keep touching the freed pcb. */
      return conn_close(c, false) ? ERR_ABRT : ERR_OK;
   }

   tcp_recved(tpcb, p->tot_len);
   c->poll_count = 0u;

   for (q = p; q != NULL && alive; q = q->next)
      alive = conn_consume(c, (const uint8_t *)q->payload, q->len);

   pbuf_free(p);
   return alive ? ERR_OK : ERR_ABRT;
}

static err_t ws_sent(void *arg, struct tcp_pcb *tpcb, u16_t len)
{
   ws_conn_t *c = (ws_conn_t *)arg;
   (void)tpcb;

   if (c == NULL)
      return ERR_OK;

   c->bytes_acked += len;
   c->poll_count = 0u;
   ws_note_io();
   /* conn_pump may close the connection and, if tcp_close fails, fall
      back to tcp_abort.  lwIP requires the callback to return ERR_ABRT
      whenever tcp_abort was called from within it, otherwise the stack
      keeps touching the now-freed pcb. */
   return conn_pump(c) ? ERR_ABRT : ERR_OK;
}

static err_t ws_poll(void *arg, struct tcp_pcb *tpcb)
{
   ws_conn_t *c = (ws_conn_t *)arg;
   (void)tpcb;

   if (c == NULL)
      return ERR_OK;

   if (++c->poll_count > WS_POLL_LIMIT) {
      (void)conn_close(c, true);
      return ERR_ABRT;
   }

   if (c->state == CONN_SEND_MEM || c->state == CONN_SEND_FILE
       || c->state == CONN_SEND_FB) {
      /* conn_pump may close the connection; if tcp_close fails it falls
         back to tcp_abort, in which case lwIP requires ERR_ABRT here so
         the stack does not touch the freed pcb. */
      return conn_pump(c) ? ERR_ABRT : ERR_OK;
   }
   return ERR_OK;
}

static void ws_err(void *arg, err_t err)
{
   ws_conn_t *c = (ws_conn_t *)arg;
   (void)err;

   if (c == NULL)
      return;

   /* lwIP has already freed the pcb */
   c->pcb = NULL;
   conn_release_resources(c);
   ws_live_remove(c);
   free(c);
}

/* SD card eject (filesystemEject): every connection with a file open on the
   card is torn down now, cleanly, while the card is still mounted. */
static bool webserver_eject(void)
{
   for (unsigned int i = 0; i < WS_LIVE_MAX; i++) {
      ws_conn_t *c = g_ws_live[i];
      if (c != NULL && (c->dl_open || c->up_file_open || c->dav_put_open ||
                        c->copy_src_open || c->copy_dst_open))
         (void)conn_close(c, true);
   }
   return true;
}

static err_t ws_accept(void *arg, struct tcp_pcb *newpcb, err_t err)
{
   ws_conn_t *c;
   (void)arg;

   if (err != ERR_OK || newpcb == NULL)
      return ERR_VAL;

   c = calloc(1u, sizeof *c);
   if (c == NULL) {
      tcp_abort(newpcb);
      return ERR_ABRT;
   }

   c->pcb = newpcb;
   c->state = CONN_RECV_HEADER;
   ws_live_add(c);

   tcp_arg(newpcb, c);
   tcp_recv(newpcb, ws_recv);
   tcp_sent(newpcb, ws_sent);
   tcp_poll(newpcb, ws_poll, WS_POLL_INTERVAL);
   tcp_err(newpcb, ws_err);
   return ERR_OK;
}

/* ------------------------------------------------------------------ */
/* Public interface                                                    */
/* ------------------------------------------------------------------ */

/* Refresh the SD-card free-space cache.  f_getfree can take hundreds
   of ms on a slow / fragmented card so it must not run from a TCP
   callback; doing it here from the cooperative poll keeps /status
   responsive without taking the listener offline.

   We compute both the free byte count and the total byte count.
   FatFs's fs->n_fatent is the total number of FAT entries; the
   usable cluster count is n_fatent - 2 (the first two entries are
   reserved).  Multiplying by fs->csize (sectors-per-cluster) and
   the sector size (FF_MAX_SS, normally 512 on SD) gives the byte
   counts that WebDAV PROPFIND reports as quota-available-bytes /
   quota-used-bytes. */
/* Incremental FAT free-cluster scan.
   f_getfree walks the whole FAT synchronously - since FF_FS_NOFSINFO=3
   that is the real FAT, ~3 s on a 32 GB card - and it runs from the poll
   loop, freezing everything: WiFi transfers stall, and a mounted ADFS
   mid-sector transfer (whose 6502 loop has no timeout) hangs the Beeb.
   Observed live: "Slow poll callback 3170929us" during the post-BREAK
   ADFS mount = wedged Master.

   So the walk is now chunked: SDSCAN_SECTS_PER_PASS FAT sectors per poll
   pass (~1 ms of PIO), totals published when the sweep completes.  A
   remount or FAT-geometry change mid-sweep abandons the sweep; the next
   TTL expiry starts a fresh one.  FAT12 (tiny cards, tiny FATs) keeps the
   direct f_getfree - it is microseconds there. */
#define SDSCAN_SECTS_PER_PASS 4u
static struct {
   bool     running;
   uint32_t next_sect;    /* offset into the FAT, in sectors */
   uint32_t free_clst;    /* free clusters counted so far */
   uint32_t ent;          /* next FAT entry index */
   /* geometry snapshot for mid-sweep invalidation */
   uint8_t  fs_type;
   uint32_t fatbase, fsize, n_fatent;
} g_sdscan;
static uint32_t g_sdscan_buf[SDSCAN_SECTS_PER_PASS * 128u]; /* word-aligned */

static void webserver_refresh_sd_free(void)
{
   uint32_t now = Pi1MHz_now_us;
   FATFS *fs = filesystemGetFsObject();

   if (fs == NULL) {
      g_sdscan.running = false;
      g_ws_sd_free_valid = false;
      return;
   }

   /* Never while HTTP data is moving - the scan chunks cost ~1 ms each and
      free space is a display figure; it can wait for a quiet moment. */
   if ((now - g_ws_last_io_us) < WS_FREE_QUIET_US)
      return;

   if (!g_sdscan.running) {
      if (!g_ws_sd_free_requested)
         return;              /* nobody has asked since the last sweep */
      /* TTL applies to starting a sweep, and to failed attempts too. */
      if ((now - g_ws_sd_free_age_us) < WS_FREE_REFRESH_US)
         return;
      g_ws_sd_free_requested = false;
      g_ws_sd_free_age_us = now;
      if (fs->fs_type != FS_FAT16 && fs->fs_type != FS_FAT32) {
         /* FAT12: FAT fits in a few sectors, the walk is trivial */
         if (!ws_sd_read_free())
            g_ws_sd_free_valid = false;
         return;
      }
      g_sdscan.running   = true;
      g_sdscan.next_sect = 0u;
      g_sdscan.free_clst = 0u;
      g_sdscan.ent       = 0u;
      g_sdscan.fs_type   = fs->fs_type;
      g_sdscan.fatbase   = (uint32_t)fs->fatbase;
      g_sdscan.fsize     = (uint32_t)fs->fsize;
      g_sdscan.n_fatent  = fs->n_fatent;
      return;
   }

   /* Remount / geometry change mid-sweep: abandon, restart after the TTL. */
   if (fs->fs_type != g_sdscan.fs_type ||
       (uint32_t)fs->fatbase != g_sdscan.fatbase ||
       (uint32_t)fs->fsize != g_sdscan.fsize ||
       fs->n_fatent != g_sdscan.n_fatent) {
      g_sdscan.running = false;
      return;
   }

   uint32_t sects = g_sdscan.fsize - g_sdscan.next_sect;
   if (sects > SDSCAN_SECTS_PER_PASS)
      sects = SDSCAN_SECTS_PER_PASS;

   if (sects != 0u) {
      if (disk_read(fs->pdrv, (BYTE *)g_sdscan_buf,
                    (LBA_t)fs->fatbase + g_sdscan.next_sect, (UINT)sects) != RES_OK) {
         g_sdscan.running = false;    /* transient error: retry after the TTL */
         g_ws_sd_free_valid = false;
         return;
      }
      g_sdscan.next_sect += sects;
      if (g_sdscan.fs_type == FS_FAT32) {
         uint32_t n = sects * 128u;
         for (uint32_t i = 0u; i < n && g_sdscan.ent < g_sdscan.n_fatent; i++, g_sdscan.ent++)
            if (g_sdscan.ent >= 2u && (g_sdscan_buf[i] & 0x0FFFFFFFu) == 0u)
               g_sdscan.free_clst++;
      } else {
         const uint16_t *e = (const uint16_t *)(const void *)g_sdscan_buf;
         uint32_t n = sects * 256u;
         for (uint32_t i = 0u; i < n && g_sdscan.ent < g_sdscan.n_fatent; i++, g_sdscan.ent++)
            if (g_sdscan.ent >= 2u && e[i] == 0u)
               g_sdscan.free_clst++;
      }
   }

   if (g_sdscan.next_sect >= g_sdscan.fsize || g_sdscan.ent >= g_sdscan.n_fatent) {
      uint64_t cluster_bytes = (uint64_t)fs->csize * 512u;
      g_ws_sd_total_bytes = (uint64_t)(g_sdscan.n_fatent - 2u) * cluster_bytes;
      g_ws_sd_free_bytes  = (uint64_t)g_sdscan.free_clst * cluster_bytes;
      g_ws_sd_free_mb     = (uint32_t)(g_ws_sd_free_bytes / (1024u * 1024u));
      g_ws_sd_free_valid  = true;
      g_ws_sd_free_age_us = Pi1MHz_now_us;  /* age counts from completion */
      g_sdscan.running    = false;
   }
}

/* Poll hook: once a reboot has been requested via POST /reboot and the
   short grace period has elapsed - long enough for the response page to
   have been delivered - let go of the card and restart the Pi.
   reboot_now() does not return. */
void webserver_poll(void)
{
   chainboot_poll();      /* a kernel.now PUT's restart, once its reply is out */

   /* A /bbc request held for wait=1: its answer, once the probe is done. */
   if (g_ws_bbc_wait != NULL && ramprobe_api_done()) {
      ws_conn_t *c = g_ws_bbc_wait;
      char *text = malloc(RAMPROBE_API_OUT);
      g_ws_bbc_wait = NULL;
      if (text == NULL) {
         (void)ws_oom(c);
      } else {
         ws_strbuf_t b;
         int status = ramprobe_api_status(text, RAMPROBE_API_OUT);
         sb_init(&b);
         sb_puts(&b, text);
         free(text);
         (void)ws_finish_typed(c, status, "OK", "application/json", &b);
      }
   }

   /* As the Beeb's HD_CARD_REBOOT does: every subsystem closes what it holds
      and the volume is dismounted first, or an unsynced FAT-service file, an
      M5000 recording or an upload's .part is cut off mid-write and leaves
      lost clusters.  filesystemEject() is one step and is false while
      something is still being written out, so the reboot just waits for a
      later pass. */
   if (g_ws_reboot_pending
       && (Pi1MHz_now_us - g_ws_reboot_at) >= WS_REBOOT_DELAY_US
       && filesystemEject()) {
#ifdef DEBUG
      RPI_BootDetail(0xFDu);  /* deliberate reboot - not a death */
      {
         const volatile unsigned int *blk = RPI_BootStageBlock();
         _clean_cache_area((const void *)(uintptr_t)blk, 64); /* reboot_now never flushes */
      }
#endif
      reboot_now();
   }

   /* Advance the active WebDAV COPY by one chunk.  Only one COPY is
      ever in flight at a time (route_dav_move_or_copy enforces this),
      so the bookkeeping is a single pointer.  ws_copy_step itself
      clears g_ws_active_copy when the transfer completes or fails. */
   if (g_ws_active_copy != NULL) {
      /* A COPY moves data with no recv or sent callbacks to stamp the I/O
         clock, so without this the free-space FAT walk would happily run in
         the middle of one - the very thing the quiet window exists to
         prevent. */
      ws_note_io();
      ws_copy_step(g_ws_active_copy);
   }

   if (g_ws_ready)
      webserver_refresh_sd_free();

   /* Perform any pending on-demand RSSI read requested by /status.
      No-op (no SDIO traffic) unless a read is pending. */
   sdio_runtime_rssi_poll();
   sdio_runtime_pktcnts_poll();
   sdio_runtime_rate_poll();
   sdio_runtime_ap_poll();
   sdio_runtime_powersave_poll();
   sdio_runtime_powersave_verify_poll();
}

void webserver_init(void)
{
   const wifi_config_t *config = wifi_get_config();
   struct tcp_pcb      *listener;
   uint16_t             port;

   g_ws_ready = false;
   ws_set_error(NULL);
   hwrng_start();          /* warm up now: the digest secret (ws_seed_secret) wants it */

   if (g_ws_listener != NULL) {
      tcp_arg(g_ws_listener, NULL);
      tcp_accept(g_ws_listener, NULL);
      tcp_close(g_ws_listener);
      g_ws_listener = NULL;
   }

   port = (config != NULL && config->http_port != 0u)
          ? config->http_port : 80u;

   listener = tcp_new_ip_type(IPADDR_TYPE_V4);
   if (listener == NULL) {
      ws_set_error("could not allocate the HTTP listener");
      return;
   }

   if (tcp_bind(listener, IP_ADDR_ANY, port) != ERR_OK) {
      tcp_close(listener);
      ws_set_error("could not bind the HTTP port");
      return;
   }

   g_ws_listener = tcp_listen_with_backlog(listener, 4u);
   if (g_ws_listener == NULL) {
      tcp_close(listener);
      ws_set_error("could not listen on the HTTP port");
      return;
   }

   tcp_arg(g_ws_listener, NULL);
   tcp_accept(g_ws_listener, ws_accept);
   filesystemRegisterEject(webserver_eject, NULL);

   /* No poll registration: webserver_poll is called from
      wifi_dispatch_poll in wifi.c so the whole WiFi stack costs a
      single slot in the main Pi1MHz poll table. */

   g_ws_ready = true;
   /* Pre-warm the SD-card free-space cache so the very first PROPFIND
      a client makes already carries quota-available-bytes /
      quota-used-bytes properties.  Without this, Windows Explorer
      receives a no-quota response on its first request and falls
      back to a fabricated default (the "86.8 GB free of 929 GB"
      report) which then sticks in the Explorer UI even after later
      PROPFINDs do include the real numbers.  f_getfree may take
      hundreds of ms on a slow / fragmented card but this only runs
      once at server bring-up; subsequent refreshes are gated by the
      WS_FREE_REFRESH_US TTL in webserver_poll. */
   g_ws_sd_free_requested = true;   /* pre-warm for the first PROPFIND */
   webserver_refresh_sd_free();
   wifi_note_http_ready();
}

bool webserver_is_ready(void)
{
   return g_ws_ready;
}

const char *webserver_last_error(void)
{
   return g_ws_error;
}
