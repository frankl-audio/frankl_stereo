/*  catflac.c     concatenate FLAC files with O_DIRECT, no re-encoding
    catflac [-v] -o outfile flacfile1 flacfile2 ...
    gcc -Wall -O2 -o catflac catflac.c
*/

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "version.h"
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ALIGN  ((size_t)4096)        /* alignment for O_DIRECT */
#define CHUNK  ((size_t)1 << 20)     /* size of one read */
#define RCAP   ((size_t)16 << 20)    /* read window, > largest possible frame */
#define WCAP   ((size_t)4 << 20)     /* write buffer */

static const char *outpath;          /* removed on error */

static void die(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  fputs("catflac: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputs(".\n", stderr);
  va_end(ap);
  if (outpath)
      unlink(outpath);
  exit(1);
}

static void *xalloc(size_t n)
{
  void *p;
  if (posix_memalign(&p, ALIGN, n))
      die("Out of memory");
  memset(p, 0, n);
  return p;
}

/* open with O_DIRECT; fall back to ordinary I/O if the fs refuses it */
static int open_direct(const char *path, int flags, int *direct)
{
  int fd = open(path, flags | O_DIRECT, 0666);
  *direct = 1;
  if (fd < 0 && errno == EINVAL) {
      fd = open(path, flags, 0666);
      *direct = 0;
      if (fd >= 0)
          fprintf(stderr, "catflac: Warning: O_DIRECT not supported for "
                  "'%s', using ordinary I/O.\n", path);
  }
  return fd;
}

/* ---------------------------------------------------------------- CRCs */

static uint8_t  crc8tab[256];
static uint16_t crc16tab[256];

static void crc_init(void)
{
  for (int i = 0; i < 256; i++) {
      uint8_t c = i;
      uint16_t d = i << 8;
      for (int k = 0; k < 8; k++) {
          c = (c & 0x80) ? (c << 1) ^ 0x07 : c << 1;
          d = (d & 0x8000) ? (d << 1) ^ 0x8005 : d << 1;
      }
      crc8tab[i] = c;
      crc16tab[i] = d;
  }
}

static uint8_t crc8(const uint8_t *p, size_t n)
{
  uint8_t c = 0;
  while (n--)
      c = crc8tab[c ^ *p++];
  return c;
}

static uint16_t crc16(uint16_t c, const uint8_t *p, size_t n)
{
  while (n--)
      c = (c << 8) ^ crc16tab[(c >> 8) ^ *p++];
  return c;
}

/* -------------------------------------------------------------- reader */

/* Sliding window buf[0..len) on file bytes [base, base+len), base aligned. */
struct rd {
  int fd;
  uint8_t *buf;
  int64_t base, size;
  size_t len;
};

/* Make bytes [pos, pos+n) available (fewer at EOF); returns the number of
 * bytes available from pos.  Invalidates earlier rd_ptr() results. */
static size_t rd_need(struct rd *R, int64_t pos, size_t n)
{
  if (n > RCAP - ALIGN)
      die("Internal error: read request too large");
  if (pos < R->base || pos > R->base + (int64_t)R->len) {
      R->base = pos & ~(int64_t)(ALIGN - 1);
      R->len = 0;
  }
  if (pos + (int64_t)n > R->base + (int64_t)RCAP) {
      size_t sh = (size_t)(pos - R->base) & ~(ALIGN - 1);
      memmove(R->buf, R->buf + sh, R->len - sh);
      R->base += sh;
      R->len -= sh;
  }
  while (R->base + (int64_t)R->len < pos + (int64_t)n &&
         R->base + (int64_t)R->len < R->size) {
      size_t al = R->len & ~(ALIGN - 1);
      size_t want = RCAP - al < CHUNK ? RCAP - al : CHUNK;
      ssize_t r = pread(R->fd, R->buf + al, want, R->base + al);
      if (r < 0) {
          if (errno == EINTR)
              continue;
          die("Read error: %s", strerror(errno));
      }
      if (al + r > R->len)
          R->len = al + r;
      if (r == 0) {                       /* file is shorter than stat said */
          R->size = R->base + R->len;
          break;
      }
  }
  return (size_t)(R->base + (int64_t)R->len - pos);
}

static const uint8_t *rd_ptr(struct rd *R, int64_t pos)
{
  return R->buf + (pos - R->base);
}

/* -------------------------------------------------------------- writer */

/* The first block is kept in memory and written last, so that the
 * STREAMINFO block can be patched when everything is known. */
struct wr {
  int fd;
  uint8_t *buf, *head;
  size_t len;
  int64_t base, total;
};

static void pwrite_all(int fd, const uint8_t *p, size_t n, int64_t off)
{
  while (n) {
      ssize_t r = pwrite(fd, p, n, off);
      if (r < 0) {
          if (errno == EINTR)
              continue;
          die("Write error: %s", strerror(errno));
      }
      p += r;
      n -= r;
      off += r;
  }
}

static void wr_put(struct wr *W, const uint8_t *p, size_t n)
{
  while (n) {
      size_t k;
      if (W->total < (int64_t)ALIGN) {
          k = ALIGN - (size_t)W->total;
          if (k > n)
              k = n;
          memcpy(W->head + W->total, p, k);
      } else {
          k = WCAP - W->len;
          if (k > n)
              k = n;
          memcpy(W->buf + W->len, p, k);
          W->len += k;
          if (W->len == WCAP) {
              pwrite_all(W->fd, W->buf, WCAP, W->base);
              W->base += WCAP;
              W->len = 0;
          }
      }
      W->total += k;
      p += k;
      n -= k;
  }
}

static void wr_close(struct wr *W)
{
  if (W->len) {                 /* pad last block, cut off the padding below */
      size_t al = (W->len + ALIGN - 1) & ~(ALIGN - 1);
      memset(W->buf + W->len, 0, al - W->len);
      pwrite_all(W->fd, W->buf, al, W->base);
  }
  if (W->total)
      pwrite_all(W->fd, W->head, ALIGN, 0);
  if (ftruncate(W->fd, W->total) < 0)
      die("Cannot truncate output file: %s", strerror(errno));
  if (close(W->fd) < 0)
      die("Cannot close output file: %s", strerror(errno));
}

/* ------------------------------------------------------- FLAC parsing */

static struct {
  unsigned minbs, maxbs, rate, channels, bps;
  uint64_t total;
  uint8_t raw[34];
} si;

static int g_variable = -1;      /* blocking strategy of the stream */

struct fhdr {
  unsigned hlen;               /* header length including CRC-8; 0 = none */
  unsigned numlen;             /* length of coded frame/sample number */
  unsigned blocksize;
  int variable;
  uint64_t num;                /* frame number (fixed) or sample number */
};

/* Is there a valid frame header at b (avail bytes readable)? */
static int parse_header(const uint8_t *b, size_t avail, struct fhdr *h)
{
  if (avail < 6 || b[0] != 0xFF || (b[1] & 0xFE) != 0xF8)
      return 0;
  unsigned bsc = b[2] >> 4, src = b[2] & 15, ch = b[3] >> 4;
  if (bsc == 0 || src == 15 || (b[3] & 1) || ((b[3] >> 1) & 7) == 3)
      return 0;
  if (ch > 10 || (ch < 8 ? ch + 1 : 2) != si.channels)
      return 0;
  h->variable = b[1] & 1;
  if (g_variable >= 0 && h->variable != g_variable)
      return 0;

  unsigned n = 1;
  uint8_t c = b[4];
  uint64_t v;
  if (c < 0x80)
      v = c;
  else {
      if (c < 0xC0 || c == 0xFF)
          return 0;
      while (c & (0x80 >> n))
          n++;
      if (n > (h->variable ? 7u : 6u))
          return 0;
      v = c & (0x7F >> n);
  }
  unsigned extra = (bsc == 6) + 2 * (bsc == 7) + (src == 12) + 2 * (src >= 13);
  unsigned hlen = 4 + n + extra + 1;
  if (avail < hlen)
      return 0;
  for (unsigned i = 1; i < n; i++) {
      if ((b[4 + i] & 0xC0) != 0x80)
          return 0;
      v = v << 6 | (b[4 + i] & 0x3F);
  }
  if (crc8(b, hlen - 1) != b[hlen - 1])
      return 0;

  const uint8_t *e = b + 4 + n;
  if (bsc == 1)
      h->blocksize = 192;
  else if (bsc < 6)
      h->blocksize = 576u << (bsc - 2);
  else if (bsc == 6)
      h->blocksize = e[0] + 1u;
  else if (bsc == 7)
      h->blocksize = (e[0] << 8 | e[1]) + 1u;
  else
      h->blocksize = 256u << (bsc - 8);
  h->hlen = hlen;
  h->numlen = n;
  h->num = v;
  return 1;
}

static unsigned put_utf8(uint8_t *p, uint64_t v)
{
  unsigned n = 2;
  if (v < 0x80) {
      p[0] = v;
      return 1;
  }
  while (n < 7 && v >> (5 * n + 1))      /* n bytes hold 5n+1 bits */
      n++;
  for (unsigned i = n - 1; i > 0; i--) {
      p[i] = 0x80 | (v & 0x3F);
      v >>= 6;
  }
  p[0] = (uint8_t)(0xFF << (8 - n)) | v;
  return n;
}

/*
 * Length of the frame at file offset p with (valid) header h, or -1.
 * The frame ends where a header with the expected next frame/sample number
 * starts and the two bytes before it are the CRC-16 of the frame.  nh gets
 * the header of the following frame, nh->hlen == 0 for the last frame.
 */
static int64_t frame_end(struct rd *R, int64_t p, const struct fhdr *h,
                       struct fhdr *nh)
{
  uint64_t next = h->variable ? h->num + h->blocksize : h->num + 1;
  size_t maxlen = (size_t)h->blocksize * si.channels * 5 + 1024;
  size_t want = 64 * 1024, i = h->hlen + 1, c = 0;
  uint16_t crc = 0;

  for (;;) {
      size_t av = rd_need(R, p, want);
      const uint8_t *b = rd_ptr(R, p);
      int ateof = p + (int64_t)av >= R->size;
      size_t lim = ateof ? av : av - 16;

      while (i < lim) {
          const uint8_t *m = memchr(b + i, 0xFF, lim - i);
          if (!m) {
              i = lim;
              break;
          }
          i = m - b;
          if (i > maxlen)
              return -1;
          if (parse_header(m, av - i, nh) && nh->num == next) {
              crc = crc16(crc, b + c, i - 2 - c);
              c = i - 2;
              if (b[i - 2] == crc >> 8 && b[i - 1] == (crc & 0xFF))
                  return i;
          }
          i++;
      }
      if (ateof) {            /* last frame, maybe followed by an ID3v1 tag */
          nh->hlen = 0;
          if (av > maxlen + 128 || av < h->hlen + 3)
              return -1;
          if (crc16(crc, b + c, av - 2 - c) == (b[av - 2] << 8 | b[av - 1]))
              return av;
          if (av > 128 + h->hlen + 3 && !memcmp(b + av - 128, "TAG", 3) &&
              crc16(0, b, av - 130) == (b[av - 130] << 8 | b[av - 129]))
              return av - 128;
          return -1;
      }
      if (i > maxlen)
          return -1;
      want = av + CHUNK;
  }
}

/* First verified frame starting in [from, to); returns its offset or -1. */
static int64_t find_frame(struct rd *R, int64_t from, int64_t to,
                        struct fhdr *h, int64_t *flen, struct fhdr *nh)
{
  int64_t x = from;
  while (x < to) {
      size_t av = rd_need(R, x, 64 * 1024);
      const uint8_t *b = rd_ptr(R, x);
      size_t lim = x + (int64_t)av >= R->size ? av : av - 16;
      if ((int64_t)lim > to - x)
          lim = to - x;
      if (lim == 0)
          break;
      const uint8_t *m = memchr(b, 0xFF, lim);
      if (!m) {
          x += lim;
          continue;
      }
      x += m - b;
      if (parse_header(m, av - (m - b), h)) {
          int64_t l = frame_end(R, x, h, nh);
          if (l > 0) {
              *flen = l;
              return x;
          }
      }
      x++;
  }
  return -1;
}

/* Parse the metadata, fill si, return the offset of the audio data. */
static int64_t read_meta(struct rd *R)
{
  int64_t pos = 0;
  size_t av = rd_need(R, 0, 10);
  const uint8_t *b = rd_ptr(R, 0);

  if (av >= 10 && !memcmp(b, "ID3", 3))       /* skip an ID3v2 tag */
      pos = 10 + ((b[6] & 127) << 21 | (b[7] & 127) << 14 |
                  (b[8] & 127) << 7 | (b[9] & 127)) + (b[5] & 0x10 ? 10 : 0);
  if (rd_need(R, pos, 4) < 4 || memcmp(rd_ptr(R, pos), "fLaC", 4))
      die("Not a FLAC file");
  pos += 4;
  for (int first = 1;; first = 0) {
      if (rd_need(R, pos, 4) < 4)
          die("Truncated metadata");
      b = rd_ptr(R, pos);
      int last = b[0] >> 7, type = b[0] & 127;
      size_t len = b[1] << 16 | b[2] << 8 | b[3];
      pos += 4;
      if (first) {
          if (type != 0 || len != 34 || rd_need(R, pos, 34) < 34)
              die("No STREAMINFO block");
          b = rd_ptr(R, pos);
          memcpy(si.raw, b, 34);
          si.minbs = b[0] << 8 | b[1];
          si.maxbs = b[2] << 8 | b[3];
          si.rate = b[10] << 12 | b[11] << 4 | b[12] >> 4;
          si.channels = ((b[12] >> 1) & 7) + 1;
          si.bps = ((b[12] & 1) << 4 | b[13] >> 4) + 1;
          si.total = (uint64_t)(b[13] & 15) << 32 | (uint64_t)b[14] << 24 |
                     b[15] << 16 | b[16] << 8 | b[17];
      }
      pos += len;
      if (pos > R->size)
          die("Truncated metadata");
      if (last)
          return pos;
  }
}

/* ---------------------------------------------------------------- main */

struct input {
  const char *name;
  int variable;                /* blocking strategy */
  unsigned bs;                 /* block size if fixed and minbs == maxbs */
  uint64_t total;              /* from STREAMINFO, 0 = unknown */
};

/* open a FLAC file, read its metadata and find its first frame */
static int64_t open_input(struct rd *R, const char *name, struct stat *st,
                          struct fhdr *h, int64_t *flen, struct fhdr *nh)
{
  int direct;
  R->fd = open_direct(name, O_RDONLY, &direct);
  if (R->fd < 0)
      die("Cannot open '%s': %s", name, strerror(errno));
  if (fstat(R->fd, st) < 0 || !S_ISREG(st->st_mode))
      die("'%s' is not a regular file", name);
  R->size = st->st_size;
  R->base = 0;
  R->len = 0;
  g_variable = -1;
  int64_t audio = read_meta(R);
  int64_t pos = find_frame(R, audio, R->size, h, flen, nh);
  if (pos < 0)
      die("No audio frame found in '%s'", name);
  g_variable = h->variable;
  return pos;
}

void usage( ) {
  fprintf(stderr,
          "catflac (version %s of frankl's stereo utilities",
          VERSION);
  fprintf(stderr, ")\nUSAGE:\n");
  fprintf(stderr,
"\n"
" catflac [--verbose] --output=outfile flacfile1 [flacfile2 ...]\n"
" catflac [-v] -o outfile flacfile1 [flacfile2 ...]\n"
"\n"
"  This program writes the concatenation of the audio data of the given\n"
"  FLAC files to outfile, without re-encoding. Reading and writing are\n"
"  done with O_DIRECT, bypassing the page cache of the system.\n"
"\n"
"  All files must have the same sample rate, number of channels and\n"
"  bits per sample. The frames are renumbered and their checksums are\n"
"  recomputed, such that the result is a regular, seekable FLAC file.\n"
"  Its only metadata is a STREAMINFO block (without MD5 sum of the audio\n"
"  data); tags, pictures etc. are not copied.\n"
"\n"
"  If all files use the same fixed block size and all but the last one\n"
"  contain a multiple of this block size of samples (this is the case\n"
"  for pieces of a file made with  cpflac --skip=a --until=b ...,\n"
"  cpflac --skip=b --until=c ..., ...), the output also has this fixed\n"
"  block size. Otherwise the output uses a variable block size.\n"
"\n"
"  The program also supports the '--version' (or '-V') option to display\n"
"  its version and the '--verbose' (or '-v') option to display the number\n"
"  of samples written.\n"
"\n"
);
}

int main(int argc, char *argv[])
{
  const char *dst = NULL;
  int optc, verbose = 0;

  static struct option longoptions[] = {
      {"output", required_argument, 0, 'o' },
      {"verbose", no_argument, 0, 'v' },
      {"version", no_argument, 0, 'V' },
      {"help", no_argument, 0, 'h' },
      {0,         0,                 0,  0 }
  };

  if (argc == 1) {
     usage();
     exit(0);
  }
  while ((optc = getopt_long(argc, argv, "o:vVh",
          longoptions, NULL)) != -1) {
      switch (optc) {
      case 'o':
        dst = optarg;
        break;
      case 'v':
        verbose = 1;
        break;
      case 'V':
        fprintf(stderr,
                "catflac (version %s of frankl's stereo utilities)\n",
                VERSION);
        exit(0);
      default:
        usage();
        exit(0);
      }
  }
  if (!dst) {
      fprintf(stderr, "catflac: Need --output=outfile . . . bye.\n");
      exit(2);
  }
  int nin = argc - optind;
  if (nin < 1) {
      fprintf(stderr, "catflac: Need at least one input file . . . bye.\n");
      exit(2);
  }

  crc_init();
  struct input *in = calloc(nin, sizeof *in);
  if (!in)
      die("Out of memory");
  struct rd R = { 0 };
  R.buf = xalloc(RCAP);
  struct stat st, dt;
  int havedst = stat(dst, &dt) == 0;
  uint8_t raw0[34];
  struct fhdr h, nh;
  int64_t flen, pos;

  /* first pass: check the inputs, choose the blocking strategy */
  int outvar = 0;
  unsigned B = 0;
  for (int i = 0; i < nin; i++) {
      in[i].name = argv[optind + i];
      open_input(&R, in[i].name, &st, &h, &flen, &nh);
      close(R.fd);
      if (havedst && dt.st_dev == st.st_dev && dt.st_ino == st.st_ino)
          die("Output file '%s' is also an input file", dst);
      if (i == 0)
          memcpy(raw0, si.raw, 34);
      else if (memcmp(raw0 + 10, si.raw + 10, 3) ||
               (raw0[13] & 0xF0) != (si.raw[13] & 0xF0))
          die("'%s' has a different sample rate, number of channels or "
              "bits per sample than '%s'", in[i].name, in[0].name);
      in[i].variable = h.variable;
      in[i].bs = !h.variable && si.minbs == si.maxbs ? si.minbs : 0;
      in[i].total = si.total;
      if (i == 0)
          B = in[i].bs;
      if (in[i].variable || in[i].bs == 0 || in[i].bs != B ||
          (i < nin - 1 && (in[i].total == 0 || in[i].total % B)))
          outvar = 1;
  }

  /* output */
  struct wr W = { 0 };
  int direct;
  W.fd = open_direct(dst, O_WRONLY | O_CREAT | O_TRUNC, &direct);
  if (W.fd < 0)
      die("Cannot create '%s': %s", dst, strerror(errno));
  outpath = dst;
  W.buf = xalloc(WCAP);
  W.head = xalloc(ALIGN);
  W.base = ALIGN;
  uint8_t hd[64] = "fLaC\x80\0\0\x22";
  memcpy(hd + 8, raw0, 34);
  wr_put(&W, hd, 42);

  /* second pass: copy and renumber all frames */
  uint64_t total = 0, nframes = 0;
  size_t minfs = 0xFFFFFF, maxfs = 0;
  unsigned minbs = 0xFFFF, maxbs = 0, lastbs = 0;
  for (int i = 0; i < nin; i++) {
      uint64_t ftotal = 0;
      pos = open_input(&R, in[i].name, &st, &h, &flen, &nh);
      for (;;) {
          rd_need(&R, pos, flen);
          const uint8_t *b = rd_ptr(&R, pos);
          uint8_t nb[24];
          memcpy(nb, b, 4);
          nb[1] = (nb[1] & 0xFE) | outvar;
          unsigned k = 4 + put_utf8(nb + 4, outvar ? total : nframes);
          unsigned rest = h.hlen - 1 - 4 - h.numlen;
          memcpy(nb + k, b + 4 + h.numlen, rest);
          k += rest;
          nb[k] = crc8(nb, k);
          k++;
          uint16_t c = crc16(0, nb, k);
          c = crc16(c, b + h.hlen, flen - h.hlen - 2);
          wr_put(&W, nb, k);
          wr_put(&W, b + h.hlen, flen - h.hlen - 2);
          nb[0] = c >> 8;
          nb[1] = c & 0xFF;
          wr_put(&W, nb, 2);

          size_t outlen = flen - h.hlen + k;
          if (outlen < minfs)
              minfs = outlen;
          if (outlen > maxfs)
              maxfs = outlen;
          if (nframes && lastbs < minbs)     /* last frame not counted */
              minbs = lastbs;
          if (h.blocksize > maxbs)
              maxbs = h.blocksize;
          lastbs = h.blocksize;
          total += h.blocksize;
          ftotal += h.blocksize;
          nframes++;

          if (nh.hlen == 0)
              break;
          pos += flen;
          h = nh;
          if ((flen = frame_end(&R, pos, &h, &nh)) < 0)
              die("Corrupt frame at offset %" PRId64 " in '%s'",
                  pos, in[i].name);
      }
      close(R.fd);
      if (!outvar && i < nin - 1 && ftotal != in[i].total)
          die("'%s' contains %" PRIu64 " samples, but its STREAMINFO says "
              "%" PRIu64, in[i].name, ftotal, in[i].total);
      if (verbose)
          fprintf(stderr, "catflac: %s: %" PRIu64 " samples.\n",
                  in[i].name, ftotal);
  }
  if (minbs > maxbs)                         /* only one frame */
      minbs = maxbs;
  if (!outvar)
      minbs = maxbs = B;

  /* patch STREAMINFO: block and frame sizes, total samples, no MD5 */
  uint8_t *s = W.head + 8;
  s[0] = minbs >> 8; s[1] = minbs;
  s[2] = maxbs >> 8; s[3] = maxbs;
  if (maxfs > 0xFFFFFF)
      minfs = maxfs = 0;
  s[4] = minfs >> 16; s[5] = minfs >> 8; s[6] = minfs;
  s[7] = maxfs >> 16; s[8] = maxfs >> 8; s[9] = maxfs;
  if (total >> 36)
      total = 0;                             /* unknown */
  s[13] = (s[13] & 0xF0) | ((total >> 32) & 15);
  s[14] = total >> 24; s[15] = total >> 16; s[16] = total >> 8; s[17] = total;
  memset(s + 18, 0, 16);
  wr_close(&W);

  if (verbose)
      fprintf(stderr, "catflac: Wrote %" PRIu64 " samples in %" PRIu64
              " frames (%s block size) to '%s'.\n", total, nframes,
              outvar ? "variable" : "fixed", dst);
  return 0;
}
