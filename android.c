/*
 * Android mode: finds where two files on ux0 lie on the card that holds ux0.
 *
 *   <dir>/emmc.img  GPT disk with the Android partitions (required), or
 *   <dir>/emmc.parts  the same disk in pieces: one file name per line, in
 *                   disk order (device/sony/vita/tools/splitemmc.py writes
 *                   gpt.bin, one <partition>.img each, gpt-backup.bin), so
 *                   one partition can be replaced without copying the rest.
 *                   The first piece holds the GPT, which places the others:
 *                   <partition>.img at its partition's first sector, the last
 *                   piece (the backup GPT) at the disk's end, holes between.
 *                   A piece shorter than its partition, raw or sparse, never
 *                   moves the ones after it; a longer one is refused.
 *   <dir>/sdcard    Android's external storage (optional)
 *
 * A bare-metal probe instead gets <dir>/results.bin (disk "results"), which
 * it writes its results into; emmc.img is then optional.
 *
 * The Android boot loader exposes exactly these sectors to Linux, as the
 * disks vitaemmc and vitasdcard; Linux never sees the Vita's file systems.
 *
 * ux0 is the memory card's, or with an SD2Vita plugin (StorageMgr, YAMT) the
 * SD card's in the game card slot. Each card that is there is read raw through
 * SceSdstor ("sdstor0:xmc-lp-ign-entire", "sdstor0:gcd-lp-ign-entire") and
 * the files looked up on it: ux0 is the exFAT volume of an SCE master block's
 * partition code 8 (the memory card), one from sector 0 (an SD card formatted
 * whole, as vita.hacks.guide's StorageMgr page formats one) or a DOS partition
 * table's (the SD specification's layout, which SceSdstor also takes). The
 * exFAT directory entries and FAT give each file's clusters, and the card
 * whose sectors are what ux0's files read (verify_extents) is ux0's: the
 * handoff names it. Both matching (the same files on both cards) is refused:
 * Linux would write one of two copies. A file whose valid data length is
 * short of its length is refused: exFAT reads the tail as zeros, the raw
 * sectors do not.
 *
 * Any of those files may be an Android sparse image with 512-byte headers
 * (splitemmc.py --sparse), which leaves out the blocks that are all zeros.
 * It is mapped in place: each RAW chunk's data starts on a sector of the
 * file and maps to its card sectors, each DONT_CARE chunk becomes a hole
 * (VITA_HANDOFF_HOLE). Images with img2simg's 28/12-byte headers, FILL or
 * CRC32 chunks are refused.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <psp2kern/io/fcntl.h>
#include "android.h"
#include "handoff.h"

/* Everything logged here also goes to <dir>/loader.log, readable from the Vita OS. */
#define LOG android_log

static char log_buf[16384];
static unsigned log_len;

static void android_log(const char *fmt, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n >= (int)sizeof(line))
		n = sizeof(line) - 1;
	loader_log("%s", line);
	if (log_len + n < sizeof(log_buf)) {
		memcpy(log_buf + log_len, line, n);
		log_len += n;
	}
}

static void write_log(const char *dir)
{
	char path[256];
	SceUID fd;

	snprintf(path, sizeof(path), "%s/loader.log", dir);
	fd = ksceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (fd < 0)
		return;
	ksceIoWrite(fd, log_buf, log_len);
	ksceIoClose(fd);
}

#define SECTOR		512
#define UX0_CODE	8
#define EXFAT_TYPE	7
#define DOS_EXFAT_TYPE	0x07	/* a DOS partition's exFAT type */

/* The cards ux0 can be on, the one the handoff names first */
static const struct {
	const char *device;
	const char *name;
	uint32_t card;
} cards[] = {
	{ "sdstor0:xmc-lp-ign-entire", "the memory card", VITA_HANDOFF_CARD_MEMORY },
	{ "sdstor0:gcd-lp-ign-entire", "the SD card in the game card slot", VITA_HANDOFF_CARD_SD },
};
#define NR_CARDS	(sizeof(cards) / sizeof(cards[0]))

#define EXFAT_ENTRY_FILE	0x85
#define EXFAT_ENTRY_STREAM	0xc0
#define EXFAT_ENTRY_NAME	0xc1
#define EXFAT_ATTR_DIRECTORY	0x10
#define EXFAT_NO_FAT_CHAIN	0x02
#define EXFAT_EOC		0xffffffff

struct sce_partition {
	uint32_t off;
	uint32_t size;
	uint8_t code;
	uint8_t type;
	uint8_t active;
	uint32_t flags;
	uint16_t unk;
} __attribute__((packed));

struct sce_master_block {
	char magic[0x20];
	uint32_t version;
	uint32_t device_size;
	uint8_t unk1[0x28];
	struct sce_partition partitions[0x10];
	uint8_t unk2[0x5e];
	uint8_t unk3[0x40];
	uint16_t sig;
} __attribute__((packed));

struct exfat_file {
	uint32_t first_cluster;
	uint64_t length;
	uint64_t valid_length;
	int no_fat_chain;
	int directory;
};

static SceUID card = -1;

static struct {
	uint32_t start;		/* card sector of the volume */
	unsigned clus_shift;	/* log2(cluster size / SECTOR) */
	uint32_t fat;		/* card sector of the FAT in use */
	uint32_t fats[2];	/* card sectors of the FATs (two with TexFAT) */
	unsigned nr_fats;
	unsigned active;	/* VolumeFlags.ActiveFat */
	uint32_t heap;		/* card sector of cluster 2 */
	uint32_t clusters;	/* ClusterCount */
	uint32_t root;
} vol;

static uint8_t sector_buf[SECTOR] __attribute__((aligned(64)));
static uint8_t fat_buf[SECTOR] __attribute__((aligned(64)));
static uint32_t fat_buf_sector = 0xffffffff;

static int card_read(uint32_t sector, void *buf)
{
	SceOff off = (SceOff)sector * SECTOR;

	if (ksceIoLseek(card, off, SCE_SEEK_SET) != off)
		return -1;
	return ksceIoRead(card, buf, SECTOR) == SECTOR ? 0 : -1;
}

static uint32_t fat_next(uint32_t cluster)
{
	uint32_t sector = vol.fat + cluster / (SECTOR / 4);

	if (sector != fat_buf_sector) {
		if (card_read(sector, fat_buf) < 0)
			return EXFAT_EOC;
		fat_buf_sector = sector;
	}
	return ((uint32_t *)fat_buf)[cluster % (SECTOR / 4)];
}

static int cluster_valid(uint32_t cluster)
{
	return cluster >= 2 && cluster < vol.clusters + 2;
}

static uint32_t cluster_sector(uint32_t cluster)
{
	return vol.heap + ((cluster - 2) << vol.clus_shift);
}

/* The next cluster of a chain, EXFAT_EOC at its end. */
static uint32_t chain_next(const struct exfat_file *f, uint32_t cluster, uint32_t index)
{
	if (f->no_fat_chain) {
		uint64_t clusters = (f->length + (SECTOR << vol.clus_shift) - 1) >>
				    (vol.clus_shift + 9);
		return index + 1 < clusters ? cluster + 1 : EXFAT_EOC;
	}
	return fat_next(cluster);
}

/*
 * ux0's exFAT volume on the card: an SCE master block's partition code 8, an
 * exFAT volume from sector 0, or the first partition of a DOS partition table.
 */
static int find_ux0(const char *name)
{
	struct sce_master_block *mb = (void *)sector_buf;
	const uint8_t *bs = sector_buf;
	unsigned sec_shift, spc_shift;

	if (card_read(0, sector_buf) < 0)
		return -1;
	vol.start = 0;
	if (!memcmp(mb->magic, "Sony Computer Entertainment Inc.", 0x20) && mb->sig == 0xaa55) {
		for (int i = 0; i < 0x10; i++) {
			if (mb->partitions[i].code == UX0_CODE &&
			    mb->partitions[i].type == EXFAT_TYPE) {
				vol.start = mb->partitions[i].off;
				break;
			}
		}
		if (!vol.start) {
			LOG("Android: no ux0 exFAT partition on %s\n", name);
			return -1;
		}
	} else if (memcmp(bs + 3, "EXFAT   ", 8)) {
		uint32_t start;

		if (bs[0x1fe] != 0x55 || bs[0x1ff] != 0xaa) {
			LOG("Android: %s has neither an SCE master block, an exFAT volume nor a DOS "
			    "partition table\n", name);
			return -1;
		}
		memcpy(&start, bs + 0x1c6, 4);
		if (bs[0x1c2] != DOS_EXFAT_TYPE || !start) {
			LOG("Android: the first partition of %s is type 0x%02X: ux0 has to be exFAT "
			    "(type 0x07)\n", name, bs[0x1c2]);
			return -1;
		}
		vol.start = start;
	}

	if (card_read(vol.start, sector_buf) < 0)
		return -1;
	if (memcmp(bs + 3, "EXFAT   ", 8)) {
		LOG("Android: ux0 on %s is not exFAT: format it as exFAT\n", name);
		return -1;
	}
	sec_shift = bs[0x6c];
	spc_shift = bs[0x6d];
	if (sec_shift < 9 || sec_shift > 12 || spc_shift > 25 - sec_shift)
		return -1;
	vol.clus_shift = sec_shift - 9 + spc_shift;
	vol.fats[0] = vol.start + ((*(uint32_t *)(bs + 0x50)) << (sec_shift - 9));
	vol.fats[1] = vol.fats[0] + ((*(uint32_t *)(bs + 0x54)) << (sec_shift - 9));
	vol.nr_fats = bs[0x6e] == 2 ? 2 : 1;
	/* VolumeFlags.ActiveFat: with two FATs (TexFAT) the second one may be current */
	vol.active = vol.nr_fats == 2 && (bs[0x6a] & 1);
	vol.fat = vol.fats[vol.active];
	vol.heap = vol.start + ((*(uint32_t *)(bs + 0x58)) << (sec_shift - 9));
	vol.clusters = *(uint32_t *)(bs + 0x5c);
	vol.root = *(uint32_t *)(bs + 0x60);
	LOG("Android: ux0 on %s at sector 0x%08X, %u-byte clusters, %u FAT(s), FAT at 0x%08X%s\n",
	    name, vol.start, SECTOR << vol.clus_shift, bs[0x6e], vol.fat,
	    (bs[0x6e] == 2 && (bs[0x6a] & 1)) ? " (second, active)" : "");
	return 0;
}

static int name_equal(const uint16_t *name, unsigned len, const char *want, unsigned want_len)
{
	if (len != want_len)
		return 0;
	for (unsigned i = 0; i < len; i++) {
		uint16_t a = name[i], b = (uint8_t)want[i];

		if (a >= 'a' && a <= 'z')
			a -= 'a' - 'A';
		if (b >= 'a' && b <= 'z')
			b -= 'a' - 'A';
		if (a != b)
			return 0;
	}
	return 1;
}

/* Looks up one path component in the directory dir. */
static int dir_find(const struct exfat_file *dir, const char *want, unsigned want_len,
		    struct exfat_file *out)
{
	uint16_t name[255];
	unsigned name_len = 0, name_have = 0;
	int secondaries = 0;
	struct exfat_file cur = { 0 };
	uint32_t cluster = dir->first_cluster, index = 0;

	while (cluster_valid(cluster)) {
		for (unsigned s = 0; s < (1u << vol.clus_shift); s++) {
			if (card_read(cluster_sector(cluster) + s, sector_buf) < 0)
				return -1;
			for (unsigned e = 0; e < SECTOR; e += 32) {
				const uint8_t *d = sector_buf + e;

				if (d[0] == 0)
					return -1;	/* end of directory */
				if (d[0] == EXFAT_ENTRY_FILE) {
					secondaries = d[1];
					memset(&cur, 0, sizeof(cur));
					cur.directory = !!(*(uint16_t *)(d + 4) & EXFAT_ATTR_DIRECTORY);
					name_len = name_have = 0;
					continue;
				}
				if (!(d[0] & 0x40) || !(d[0] & 0x80)) {
					/* another primary entry, or an unused one */
					secondaries = 0;
					continue;
				}
				if (!secondaries)
					continue;
				secondaries--;
				if (d[0] == EXFAT_ENTRY_STREAM) {
					cur.no_fat_chain = !!(d[1] & EXFAT_NO_FAT_CHAIN);
					name_len = d[3];
					cur.valid_length = *(uint64_t *)(d + 8);
					cur.first_cluster = *(uint32_t *)(d + 20);
					cur.length = *(uint64_t *)(d + 24);
				} else if (d[0] == EXFAT_ENTRY_NAME) {
					for (unsigned c = 0; c < 15 && name_have < name_len; c++)
						name[name_have++] = *(uint16_t *)(d + 2 + c * 2);
				} else {
					continue;
				}
				if (!secondaries && name_have == name_len &&
				    name_equal(name, name_len, want, want_len)) {
					*out = cur;
					return 0;
				}
			}
		}
		cluster = chain_next(dir, cluster, index++);
	}
	return -1;
}

/* Resolves "ux0:a/b/c" to its directory entry. */
static int path_find(const char *path, struct exfat_file *out)
{
	struct exfat_file cur = { .first_cluster = vol.root, .directory = 1 };
	const char *p;

	if (strncmp(path, "ux0:", 4))
		return -1;
	p = path + 4;
	while (*p) {
		const char *end;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		end = strchr(p, '/');
		if (!end)
			end = p + strlen(p);
		if (!cur.directory || dir_find(&cur, p, end - p, &cur) < 0)
			return -1;
		p = end;
	}
	*out = cur;
	return 0;
}

static uint8_t file_buf[SECTOR] __attribute__((aligned(64)));

/* The file sector each extent of h starts at (unused for holes). */
static uint32_t extent_file_sector[VITA_HANDOFF_MAX_EXTENTS];

/*
 * Reads the first and last sector of each extent twice, through the file and
 * raw from the card, so a wrong cluster chain cannot reach Linux (which would
 * read, and write, other files' sectors).  Holes have nothing to read.  Logs
 * the extent table when @log is set.
 */
static int verify_extents(const char *path, const struct vita_handoff *h, unsigned first,
			  uint64_t length, int log)
{
	int checked = 0, differ = 0;
	SceUID fd;

	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) {
		LOG("Android: %s: cannot open it to check: 0x%08X\n", path, fd);
		return -5;
	}
	for (unsigned i = first; i < h->nr_extents; i++) {
		const struct vita_handoff_extent *e = &h->extents[i];
		uint64_t file_sector = extent_file_sector[i];
		uint32_t k = 0;

		if (e->start == VITA_HANDOFF_HOLE) {
			if (log && i - first < 48)
				LOG("  extent %u: hole, %u sectors\n", i - first, e->count);
			continue;
		}
		if (log && i - first < 48)
			LOG("  extent %u: file sector %u -> card 0x%08X, %u sectors\n", i - first,
			    (unsigned)file_sector, e->start, e->count);
		while (k < e->count) {
			SceOff off = (SceOff)(file_sector + k) * SECTOR;
			int want = (uint64_t)off + SECTOR <= length ? SECTOR : (int)(length - off);

			/* past a boot image's written part (boot_image_end) the card is not the file */
			if ((uint64_t)off >= length) {
				if (k == e->count - 1)
					break;
				k = e->count - 1;
				continue;
			}
			if (ksceIoPread(fd, file_buf, want, off) != want ||
			    card_read(e->start + k, sector_buf) < 0) {
				LOG("Android: %s: extent %u: read failed\n", path, i - first);
				differ++;
			} else {
				checked++;
				if (memcmp(file_buf, sector_buf, want) && differ++ < 4) {
					LOG("Android: %s: file sector %u != card sector 0x%08X\n",
					    path, (unsigned)(file_sector + k), e->start + k);
					LOG("    file %08X %08X %08X %08X, card %08X %08X %08X %08X\n",
					    ((uint32_t *)file_buf)[0], ((uint32_t *)file_buf)[1],
					    ((uint32_t *)file_buf)[2], ((uint32_t *)file_buf)[3],
					    ((uint32_t *)sector_buf)[0], ((uint32_t *)sector_buf)[1],
					    ((uint32_t *)sector_buf)[2], ((uint32_t *)sector_buf)[3]);
				}
			}
			if (k == e->count - 1)
				break;
			k = e->count - 1;
		}
	}
	ksceIoClose(fd);
	LOG("Android: %s: %u extent(s), %d sectors checked, %d differ\n", path,
	    h->nr_extents - first, checked, differ);
	return differ ? -5 : 0;
}

static void use_fat(unsigned n)
{
	vol.fat = vol.fats[n];
	fat_buf_sector = 0xffffffff;
}

/* The card extents of the file being mapped, in file order, with the FAT in use. */
static struct vita_handoff_extent file_map[VITA_HANDOFF_MAX_EXTENTS];
static unsigned file_map_len;

static int file_clusters(const char *path, const struct exfat_file *f, uint64_t sectors)
{
	uint32_t cluster = f->first_cluster, index = 0;

	file_map_len = 0;
	while (sectors) {
		struct vita_handoff_extent *last = &file_map[file_map_len ? file_map_len - 1 : 0];
		uint32_t start, count;

		if (!cluster_valid(cluster))
			return -3;
		start = cluster_sector(cluster);
		count = 1u << vol.clus_shift;
		if (count > sectors)
			count = sectors;
		sectors -= count;

		if (file_map_len && last->start + last->count == start) {
			last->count += count;
		} else {
			if (file_map_len >= VITA_HANDOFF_MAX_EXTENTS) {
				LOG("Android: %s is in more than %u pieces\n", path,
				    VITA_HANDOFF_MAX_EXTENTS);
				return -4;
			}
			file_map[file_map_len].start = start;
			file_map[file_map_len].count = count;
			file_map_len++;
		}
		if (sectors)
			cluster = chain_next(f, cluster, index++);
	}
	LOG("Android: %s: %s, first cluster %u, %s FAT\n", path,
	    f->no_fat_chain ? "contiguous" : "FAT chain", f->first_cluster,
	    vol.fat == vol.fats[1] ? "second" : "first");
	return 0;
}

/*
 * Appends count disk sectors: file sectors from file_sector at card sector
 * start, or a hole (start VITA_HANDOFF_HOLE).  Merged with the extent before
 * when that is the same file's and continues it.
 */
static int append_extent(const char *path, struct vita_handoff *h, unsigned max_extents,
			 unsigned first, uint32_t start, uint32_t count, uint32_t file_sector)
{
	unsigned n = h->nr_extents;

	if (!count)
		return 0;
	if (n > first) {
		struct vita_handoff_extent *last = &h->extents[n - 1];
		int hole = start == VITA_HANDOFF_HOLE, last_hole = last->start == VITA_HANDOFF_HOLE;

		if (hole ? last_hole :
		    !last_hole && last->start + last->count == start &&
		    extent_file_sector[n - 1] + last->count == file_sector) {
			last->count += count;
			return 0;
		}
	}
	if (n >= max_extents) {
		LOG("Android: %s takes the disks past %u extents\n", path, max_extents);
		return -4;
	}
	h->extents[n].start = start;
	h->extents[n].count = count;
	extent_file_sector[n] = file_sector;
	h->nr_extents++;
	return 0;
}

/* Appends the card extents of file sectors [file_sector, file_sector + count). */
static int map_range(const char *path, struct vita_handoff *h, unsigned max_extents,
		     unsigned first, uint32_t file_sector, uint32_t count)
{
	uint32_t at = 0;

	for (unsigned i = 0; i < file_map_len && count; i++) {
		uint32_t n = file_map[i].count;

		if (file_sector < at + n) {
			uint32_t skip = file_sector - at;
			uint32_t take = n - skip < count ? n - skip : count;
			int ret = append_extent(path, h, max_extents, first, file_map[i].start + skip,
						take, file_sector);

			if (ret < 0)
				return ret;
			file_sector += take;
			count -= take;
		}
		at += n;
	}
	return count ? -3 : 0;
}

/*
 * The bytes of an Android boot image (system/core/mkbootimg/bootimg.h) that its
 * header accounts for: the header page, then the kernel, ramdisk and second
 * stage, then from version 1 the recovery DTBO and from version 2 the DTB, each
 * padded to a page. 0 when path is not a boot image.
 */
static uint8_t boot_header[1664] __attribute__((aligned(64)));

static uint64_t boot_image_end(const char *path)
{
	const uint32_t *w = (const uint32_t *)boot_header;
	uint32_t page, version;
	uint64_t end;
	SceUID fd;
	int n;

	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0)
		return 0;
	n = ksceIoPread(fd, boot_header, sizeof(boot_header), 0);
	ksceIoClose(fd);
	if (n < 1632 || memcmp(boot_header, "ANDROID!", 8))
		return 0;
	page = w[9];
	version = w[10];
	if (page < 2048 || page > 65536 || (page & (page - 1)))
		return 0;
#define BOOT_PAGES(bytes) (((uint64_t)(bytes) + page - 1) / page * page)
	end = page + BOOT_PAGES(w[2]) + BOOT_PAGES(w[4]) + BOOT_PAGES(w[6]);
	if (version >= 1 && version <= 2)
		end += BOOT_PAGES(w[408]);			/* recovery_dtbo_size at 1632 */
	if (version == 2 && n >= 1652)
		end += BOOT_PAGES(w[412]);			/* dtb_size at 1648 */
#undef BOOT_PAGES
	return end;
}

/* Android sparse images (system/core/libsparse/sparse_format.h) */
#define SPARSE_MAGIC		0xed26ff3a
#define SPARSE_RAW		0xcac1
#define SPARSE_FILL		0xcac2
#define SPARSE_DONT_CARE	0xcac3
#define SPARSE_CRC32		0xcac4
#define SPARSE_WRITE_IT		"write it with device/sony/vita/tools/splitemmc.py --sparse " \
				"(512-byte headers)"

struct sparse_header {
	uint32_t magic;
	uint16_t major_version;
	uint16_t minor_version;
	uint16_t file_hdr_sz;
	uint16_t chunk_hdr_sz;
	uint32_t blk_sz;
	uint32_t total_blks;
	uint32_t total_chunks;
	uint32_t image_checksum;
} __attribute__((packed));

struct sparse_chunk {
	uint16_t chunk_type;
	uint16_t reserved1;
	uint32_t chunk_sz;
	uint32_t total_sz;
} __attribute__((packed));

/* Static and cache-line aligned, as the loader's other read buffers */
static uint8_t sparse_buf[64] __attribute__((aligned(64)));

/* 1 when path is a sparse image that can be mapped, 0 when it is no sparse image. */
static int read_sparse_header(const char *path, const struct exfat_file *f,
			      struct sparse_header *sh)
{
	uint64_t sectors;
	SceUID fd;
	int n;

	if (f->length < sizeof(*sh))
		return 0;
	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) {
		LOG("Android: %s: cannot open it: 0x%08X\n", path, fd);
		return -2;
	}
	n = ksceIoPread(fd, sparse_buf, sizeof(*sh), 0);
	ksceIoClose(fd);
	if (n != sizeof(*sh)) {
		LOG("Android: %s: cannot read it: 0x%08X\n", path, n);
		return -2;
	}
	memcpy(sh, sparse_buf, sizeof(*sh));
	if (sh->magic != SPARSE_MAGIC)
		return 0;
	if (sh->major_version != 1 || sh->minor_version != 0) {
		LOG("Android: %s: sparse image version %u.%u, not 1.0: " SPARSE_WRITE_IT "\n", path,
		    sh->major_version, sh->minor_version);
		return -2;
	}
	if (sh->file_hdr_sz < sizeof(*sh) || sh->file_hdr_sz % SECTOR ||
	    sh->chunk_hdr_sz < sizeof(struct sparse_chunk) || sh->chunk_hdr_sz % SECTOR) {
		LOG("Android: %s: sparse image with %u/%u-byte headers, which cannot be mapped: "
		    SPARSE_WRITE_IT "\n", path, sh->file_hdr_sz, sh->chunk_hdr_sz);
		return -2;
	}
	if (!sh->blk_sz || sh->blk_sz % SECTOR) {
		LOG("Android: %s: sparse block size %u is not whole sectors: " SPARSE_WRITE_IT "\n",
		    path, sh->blk_sz);
		return -2;
	}
	sectors = (uint64_t)sh->total_blks * sh->blk_sz / SECTOR;
	if (!sectors || sectors > 0xffffffffULL) {
		LOG("Android: %s: sparse image of %u blocks of %u bytes\n", path, sh->total_blks,
		    sh->blk_sz);
		return -2;
	}
	return 1;
}

/*
 * Appends a sparse image's disk: its RAW chunks' data as card extents (file
 * sectors through file_map), its DONT_CARE chunks as holes.
 */
static int map_sparse(const char *path, const struct exfat_file *f,
		      const struct sparse_header *sh, struct vita_handoff *h,
		      unsigned max_extents, unsigned first)
{
	uint64_t pos = sh->file_hdr_sz, disk = 0, total = (uint64_t)sh->total_blks * sh->blk_sz;
	struct sparse_chunk ch;
	SceUID fd;
	int ret = 0;

	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) {
		LOG("Android: %s: cannot open it: 0x%08X\n", path, fd);
		return -2;
	}
	for (uint32_t i = 0; i < sh->total_chunks && !ret; i++) {
		uint64_t bytes;

		if (pos + sh->chunk_hdr_sz > f->length ||
		    ksceIoPread(fd, sparse_buf, sizeof(ch), pos) != sizeof(ch)) {
			LOG("Android: %s: cannot read sparse chunk %u of %u\n", path, i,
			    sh->total_chunks);
			ret = -2;
			break;
		}
		memcpy(&ch, sparse_buf, sizeof(ch));
		bytes = (uint64_t)ch.chunk_sz * sh->blk_sz;
		if (disk + bytes > total) {
			LOG("Android: %s: sparse chunk %u ends past the image's %u blocks\n", path, i,
			    sh->total_blks);
			ret = -2;
			break;
		}
		switch (ch.chunk_type) {
		case SPARSE_RAW:
			if (ch.total_sz != sh->chunk_hdr_sz + bytes || pos + ch.total_sz > f->length) {
				LOG("Android: %s: sparse chunk %u: %u bytes for %u blocks\n", path, i,
				    ch.total_sz, ch.chunk_sz);
				ret = -2;
				break;
			}
			ret = map_range(path, h, max_extents, first,
					(pos + sh->chunk_hdr_sz) / SECTOR, bytes / SECTOR);
			break;
		case SPARSE_DONT_CARE:
			if (ch.total_sz != sh->chunk_hdr_sz) {
				LOG("Android: %s: sparse chunk %u: %u bytes for no data\n", path, i,
				    ch.total_sz);
				ret = -2;
				break;
			}
			ret = append_extent(path, h, max_extents, first, VITA_HANDOFF_HOLE,
					    bytes / SECTOR, 0);
			break;
		case SPARSE_FILL:
		case SPARSE_CRC32:
			LOG("Android: %s: sparse chunk %u is a %s chunk, which cannot be mapped: "
			    SPARSE_WRITE_IT "\n", path, i,
			    ch.chunk_type == SPARSE_FILL ? "FILL" : "CRC32");
			ret = -2;
			break;
		default:
			LOG("Android: %s: sparse chunk %u has the unknown type 0x%04X\n", path, i,
			    ch.chunk_type);
			ret = -2;
			break;
		}
		pos += ch.total_sz;
		disk += bytes;
	}
	ksceIoClose(fd);
	if (ret < 0)
		return ret;
	if (disk != total) {
		LOG("Android: %s: the sparse chunks give %u of the image's %u blocks\n", path,
		    (unsigned)(disk / sh->blk_sz), sh->total_blks);
		return -2;
	}
	if (pos != f->length) {
		LOG("Android: %s: %u bytes after the last sparse chunk\n", path,
		    (unsigned)(f->length - pos));
		return -2;
	}
	return 0;
}

/* Appends the disk sectors of path (sh: a sparse image) with the FAT in use. */
static int map_file(const char *path, const struct exfat_file *f, const struct sparse_header *sh,
		    struct vita_handoff *h, unsigned max_extents, uint64_t sectors)
{
	unsigned first = h->nr_extents;
	int ret = file_clusters(path, f, sectors);

	if (ret < 0)
		return ret;
	if (sh)
		return map_sparse(path, f, sh, h, max_extents, first);
	return map_range(path, h, max_extents, first, 0, sectors);
}

/*
 * Appends the card extents of path; returns their number, or < 0.  A chain
 * that fails the check is built again from the other FAT copy (TexFAT), in
 * case VolumeFlags.ActiveFat does not name the current one.
 */
static int file_extents(const char *path, struct vita_handoff *h, unsigned max_extents,
			int whole_sectors)
{
	struct exfat_file f;
	struct sparse_header sh;
	uint64_t sectors, checked;
	unsigned first = h->nr_extents, data = 0, holes = 0;
	int ret, sparse;

	if (path_find(path, &f) < 0 || f.directory)
		return -1;
	/*
	 * A sparse copy (cp of a truncate-padded file) leaves ValidDataLength short:
	 * the clusters past it hold whatever the card had, which the kernel would
	 * read through the raw extents. A boot image is taken when everything its
	 * header describes was written; the rest of its partition is stale padding.
	 * An Android sparse image has to be written in full.
	 */
	checked = f.length;
	if (f.valid_length != f.length) {
		uint64_t end = boot_image_end(path);

		if (!end || end > f.valid_length) {
			LOG("Android: %s: only %u of %u MiB written, refusing it\n", path,
			    (unsigned)(f.valid_length >> 20), (unsigned)(f.length >> 20));
			return -2;
		}
		LOG("Android: %s: %u KiB boot image in %u KiB written of %u MiB; "
		    "the rest is not zeroed\n", path, (unsigned)(end >> 10),
		    (unsigned)(f.valid_length >> 10), (unsigned)(f.length >> 20));
		checked = f.valid_length;
	}
	sparse = read_sparse_header(path, &f, &sh);
	if (sparse < 0)
		return sparse;
	/* a piece of a disk that ends mid-sector would shift everything after it */
	if (!sparse && whole_sectors && f.length % SECTOR) {
		LOG("Android: %s is not a whole number of sectors\n", path);
		return -2;
	}
	sectors = (f.length + SECTOR - 1) / SECTOR;
	if (!sectors || sectors > 0xffffffffULL)
		return -2;

	ret = map_file(path, &f, sparse ? &sh : NULL, h, max_extents, sectors);
	if (!ret)
		ret = verify_extents(path, h, first, checked, 1);
	if (ret == -5 && !f.no_fat_chain && vol.nr_fats == 2) {
		LOG("Android: %s: trying the other FAT\n", path);
		h->nr_extents = first;
		use_fat(!vol.active);
		ret = map_file(path, &f, sparse ? &sh : NULL, h, max_extents, sectors);
		if (!ret)
			ret = verify_extents(path, h, first, checked, 1);
		use_fat(vol.active);
	}
	if (ret < 0)
		return ret;
	if (sparse) {
		for (unsigned i = first; i < h->nr_extents; i++) {
			if (h->extents[i].start == VITA_HANDOFF_HOLE)
				holes++;
			else
				data++;
		}
		LOG("Android: %s: sparse, %u data extent(s), %u hole(s), %u MiB on the card "
		    "for a %u MiB partition\n", path, data, holes, (unsigned)(f.length >> 20),
		    (unsigned)(((uint64_t)sh.total_blks * sh.blk_sz) >> 20));
	}
	return h->nr_extents - first;
}

static int add_disk(struct vita_handoff *h, const char *dir, const char *file,
		    const char *label, int required)
{
	char path[256];
	struct vita_handoff_disk *d = &h->disks[h->nr_disks];
	uint64_t sectors = 0;
	int n;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	d->first_extent = h->nr_extents;
	n = file_extents(path, h, VITA_HANDOFF_MAX_EXTENTS, 0);
	if (n < 0) {
		h->nr_extents = d->first_extent;
		if (n == -1 && !required) {
			LOG("Android: no %s\n", path);
			return 0;
		}
		LOG("Android: cannot map %s (%d)\n", path, n);
		return -1;
	}
	d->nr_extents = n;
	strncpy(d->label, label, sizeof(d->label) - 1);
	for (int i = 0; i < n; i++)
		sectors += h->extents[d->first_extent + i].count;
	LOG("Android: %s -> %s, %u MiB in %d extent(s)\n", path, label,
	    (unsigned)(sectors >> 11), n);
	h->nr_disks++;
	return 0;
}

static void log_disk(const char *what, const char *label, struct vita_handoff *h,
		     struct vita_handoff_disk *d)
{
	uint64_t sectors = 0;

	for (uint32_t i = 0; i < d->nr_extents; i++)
		sectors += h->extents[d->first_extent + i].count;
	LOG("Android: %s -> %s, %u MiB in %u extent(s)\n", what, label,
	    (unsigned)(sectors >> 11), (unsigned)d->nr_extents);
}

/* The next name in a manifest (one per line), NUL-terminated in place; NULL at the end. */
static char *next_line(char **cursor)
{
	char *line, *end;

	while ((line = *cursor) && *line) {
		for (end = line; *end && *end != '\r' && *end != '\n'; end++)
			;
		*cursor = *end ? end + 1 : NULL;
		*end = '\0';
		if (*line)
			return line;
	}
	return NULL;
}

/* Reads <dir>/<manifest> into list; its length, or negative. */
static int read_manifest(const char *dir, const char *manifest, char *list, unsigned size)
{
	char path[256];
	SceUID fd;
	int n;

	snprintf(path, sizeof(path), "%s/%s", dir, manifest);
	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0)
		return fd;
	n = ksceIoRead(fd, list, size - 1);
	ksceIoClose(fd);
	if (n < 0)
		return n;
	list[n] = '\0';
	return n;
}

/* The partitions of a disk's GPT, read from its first piece */
#define GPT_MAX_PARTS	32
#define GPT_ENTRY_SIZE	128
static uint8_t gpt_buf[GPT_MAX_PARTS * GPT_ENTRY_SIZE] __attribute__((aligned(64)));
static struct gpt_part {
	char name[37];
	uint64_t first, last;
} gpt_parts[GPT_MAX_PARTS];
static unsigned gpt_nparts;
static uint64_t gpt_disk_sectors;	/* through the backup header, the disk's last sector */

static int read_gpt(const char *path)
{
	uint64_t entry_lba, backup;
	uint32_t entries, entry_size;
	SceUID fd;
	int n;

	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) {
		LOG("Android: %s: cannot open it: 0x%08X\n", path, fd);
		return -1;
	}
	n = ksceIoPread(fd, gpt_buf, SECTOR, SECTOR);
	if (n != SECTOR || memcmp(gpt_buf, "EFI PART", 8)) {
		ksceIoClose(fd);
		LOG("Android: %s holds no GPT header in its second sector: the first file "
		    "emmc.parts names must be the disk's start (splitemmc.py's gpt.bin)\n", path);
		return -1;
	}
	memcpy(&backup, gpt_buf + 0x20, 8);
	memcpy(&entry_lba, gpt_buf + 0x48, 8);
	memcpy(&entries, gpt_buf + 0x50, 4);
	memcpy(&entry_size, gpt_buf + 0x54, 4);
	if (entry_size != GPT_ENTRY_SIZE) {
		ksceIoClose(fd);
		LOG("Android: %s: GPT entries of %u bytes, not %u\n", path, entry_size,
		    GPT_ENTRY_SIZE);
		return -1;
	}
	if (entries > GPT_MAX_PARTS)
		entries = GPT_MAX_PARTS;
	n = ksceIoPread(fd, gpt_buf, entries * GPT_ENTRY_SIZE, entry_lba * SECTOR);
	ksceIoClose(fd);
	if (n != (int)(entries * GPT_ENTRY_SIZE)) {
		LOG("Android: %s: cannot read its GPT entries: 0x%08X\n", path, n);
		return -1;
	}
	gpt_nparts = 0;
	for (uint32_t i = 0; i < entries; i++) {
		const uint8_t *e = gpt_buf + i * GPT_ENTRY_SIZE;
		struct gpt_part *p = &gpt_parts[gpt_nparts];
		static const uint8_t unused[16];
		unsigned c;

		if (!memcmp(e, unused, sizeof(unused)))
			continue;
		memcpy(&p->first, e + 32, 8);
		memcpy(&p->last, e + 40, 8);
		/* UTF-16LE: the partition names here are ASCII */
		for (c = 0; c < 36 && (e[56 + 2 * c] || e[57 + 2 * c]); c++)
			p->name[c] = e[57 + 2 * c] ? '?' : (char)e[56 + 2 * c];
		p->name[c] = '\0';
		gpt_nparts++;
	}
	gpt_disk_sectors = backup + 1;
	return 0;
}

/* The partition a piece named <partition>.img is, or NULL */
static const struct gpt_part *gpt_part_of(const char *piece)
{
	size_t len = strlen(piece);

	if (len < 5 || strcmp(piece + len - 4, ".img"))
		return NULL;
	for (unsigned i = 0; i < gpt_nparts; i++)
		if (strlen(gpt_parts[i].name) == len - 4 &&
		    !strncmp(gpt_parts[i].name, piece, len - 4))
			return &gpt_parts[i];
	return NULL;
}

/* The disk sectors a piece stands for: a sparse image's whole size, else its length */
static int64_t piece_sectors(const char *path)
{
	struct exfat_file f;
	struct sparse_header sh;
	int sparse;

	if (path_find(path, &f) < 0 || f.directory)
		return -1;
	sparse = read_sparse_header(path, &f, &sh);
	if (sparse < 0)
		return -1;
	if (sparse)
		return (int64_t)sh.total_blks * sh.blk_sz / SECTOR;
	return (int64_t)((f.length + SECTOR - 1) / SECTOR);
}

/* The disk sectors of h's extents from first on */
static uint64_t extents_sectors(const struct vita_handoff *h, unsigned first)
{
	uint64_t sectors = 0;

	for (unsigned i = first; i < h->nr_extents; i++)
		sectors += h->extents[i].count;
	return sectors;
}

/*
 * One disk from the files <dir>/<manifest> lists, in order, placed by the GPT
 * in the first: each <partition>.img at its partition's first sector, the
 * last file ending at the disk's last sector, holes (zeros, not writable)
 * between them and after a file shorter than its partition.
 */
static int add_disk_parts(struct vita_handoff *h, const char *dir, const char *manifest,
			  const char *label)
{
	static char list[1024];
	char path[256];
	struct vita_handoff_disk *d = &h->disks[h->nr_disks];
	char *cursor = list, *line, *next;
	int n, pieces = 0;

	n = read_manifest(dir, manifest, list, sizeof(list));
	if (n < 0) {
		LOG("Android: no %s/emmc.img or %s/%s\n", dir, dir, manifest);
		return -1;
	}
	if (n == 0) {
		LOG("Android: %s/%s is empty\n", dir, manifest);
		return -1;
	}

	d->first_extent = h->nr_extents;
	for (line = next_line(&cursor); line; line = next, pieces++) {
		const struct gpt_part *part = NULL;
		uint64_t at, room, pos = extents_sectors(h, d->first_extent);
		int64_t sectors;

		next = next_line(&cursor);
		snprintf(path, sizeof(path), "%s/%s", dir, line);
		if (!pieces && read_gpt(path))
			goto fail;
		sectors = piece_sectors(path);
		if (sectors < 0) {
			LOG("Android: cannot map %s\n", path);
			goto fail;
		}
		if (!pieces) {
			at = 0;
			room = gpt_disk_sectors;
			for (unsigned i = 0; i < gpt_nparts; i++)
				if (gpt_parts[i].first < room)
					room = gpt_parts[i].first;
		} else if ((part = gpt_part_of(line))) {
			at = part->first;
			room = part->last + 1 - part->first;
		} else if (!next) {
			if ((uint64_t)sectors > gpt_disk_sectors) {
				LOG("Android: %s is longer than the disk\n", path);
				goto fail;
			}
			at = gpt_disk_sectors - sectors;
			room = sectors;
		} else {
			LOG("Android: %s names no partition of the GPT in %s/%s: call it "
			    "<partition>.img, or put it last if it is the backup GPT\n", path, dir,
			    line);
			goto fail;
		}
		if ((uint64_t)sectors > room) {
			LOG("Android: %s is %u MiB, its place on the disk %u MiB: make the partition "
			    "bigger in the GPT (mkemmc.py) and copy the set's pieces again\n", path,
			    (unsigned)(sectors >> 11), (unsigned)(room >> 11));
			goto fail;
		}
		if (pos > at) {
			LOG("Android: %s starts at sector %u, the file before it ends at %u: "
			    "emmc.parts lists the pieces out of disk order\n", path, (unsigned)at,
			    (unsigned)pos);
			goto fail;
		}
		if (append_extent(path, h, VITA_HANDOFF_MAX_EXTENTS, d->first_extent,
				  VITA_HANDOFF_HOLE, at - pos, 0))
			goto fail;
		n = file_extents(path, h, VITA_HANDOFF_MAX_EXTENTS, 1);
		if (n < 0) {
			LOG("Android: cannot map %s (%d)\n", path, n);
			goto fail;
		}
		if (part && append_extent(path, h, VITA_HANDOFF_MAX_EXTENTS, d->first_extent,
					  VITA_HANDOFF_HOLE, room - sectors, 0))
			goto fail;
		if (part && sectors < (int64_t)room)
			LOG("Android: %s: %u of its partition's %u MiB, the rest a hole\n", path,
			    (unsigned)(sectors >> 11), (unsigned)(room >> 11));
	}
	if (!pieces) {
		LOG("Android: %s/%s names no files\n", dir, manifest);
		return -1;
	}
	if (extents_sectors(h, d->first_extent) != gpt_disk_sectors) {
		LOG("Android: %s/%s maps %u sectors where the GPT has %u: its last file must be "
		    "the backup GPT\n", dir, manifest,
		    (unsigned)extents_sectors(h, d->first_extent), (unsigned)gpt_disk_sectors);
		goto fail;
	}
	d->nr_extents = h->nr_extents - d->first_extent;
	strncpy(d->label, label, sizeof(d->label) - 1);
	snprintf(path, sizeof(path), "%s/%s (%d files)", dir, manifest, pieces);
	log_disk(path, label, h, d);
	h->nr_disks++;
	return 0;

fail:
	h->nr_extents = d->first_extent;
	return -1;
}

/* emmc.img if there is one, else the pieces emmc.parts names. */
static int add_emmc(struct vita_handoff *h, const char *dir, int required)
{
	char path[256];
	struct exfat_file f;

	snprintf(path, sizeof(path), "%s/emmc.img", dir);
	if (path_find(path, &f) == 0)
		return add_disk(h, dir, "emmc.img", "emmc", 1);
	snprintf(path, sizeof(path), "%s/emmc.parts", dir);
	if (path_find(path, &f) < 0 && !required) {
		LOG("Android: no %s/emmc.img\n", dir);
		return 0;
	}
	return add_disk_parts(h, dir, "emmc.parts", "emmc");
}

/* <dir>/cmdline.txt (optional), newlines turned into spaces */
static void read_cmdline(const char *dir, struct vita_handoff *h)
{
	char path[256];
	SceUID fd;
	int n;

	snprintf(path, sizeof(path), "%s/cmdline.txt", dir);
	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0)
		return;
	n = ksceIoRead(fd, h->cmdline, sizeof(h->cmdline) - 1);
	ksceIoClose(fd);
	if (n <= 0) {
		h->cmdline[0] = '\0';
		return;
	}
	h->cmdline[n] = '\0';
	for (int i = 0; i < n; i++)
		if (h->cmdline[i] == '\n' || h->cmdline[i] == '\r')
			h->cmdline[i] = ' ';
	LOG("Android: cmdline.txt: %s\n", h->cmdline);
}

/* SceSblFwLoaderForDriver: what Sony's drivers load their devices' firmware with */
int ksceSblFwLoaderLock(const char *path, int zero);
int ksceSblFwLoaderLoad(int one, void *dst, SceSize max, SceSize *size);
int ksceSblFwLoaderUnlock(void);

/* Each module's data segment, as the driver that loads it in the Vita OS; max is its buffer */
static const struct {
	const char *module;
	const char *name;
	unsigned max;
} firmware[] = {
	/* SceCodecEngineWrapper: Venezia (vita-venezia), below the image's heap at 0x40a00000 */
	{ "os0:kd/vnzimg.skprx", "vita/vnzimg.bin", 0x200000 },
	/* SceCodecEngineWrapper: the VIP (vita-vip) */
	{ "os0:kd/vipimg.skprx", "vita/vipimg.bin", 0xbf000 },
	/* SceWlanBt: the 88W8787's (mwifiex_sdio, btmrvl_sdio), for its Ax revision */
	{ "os0:kd/wlanbt_robin_img_ax.skprx", "mrvl/sd8787_uapsta.bin", 0x80000 },
};

unsigned android_firmware_space(void)
{
	unsigned i, space = 0;

	for (i = 0; i < sizeof(firmware) / sizeof(firmware[0]); i++)
		space += (firmware[i].max + 0xfff) & ~0xfffu;
	return space;
}

int android_firmware(const char *dir, struct vita_handoff *h)
{
	uint32_t off = VITA_HANDOFF_FIRMWARE_OFFSET;
	unsigned i;

	for (i = 0; i < sizeof(firmware) / sizeof(firmware[0]); i++) {
		struct vita_handoff_firmware *f = &h->firmware[i];
		SceSize size = 0;
		int ret, unlock;

		ret = ksceSblFwLoaderLock(firmware[i].module, 0);
		if (ret >= 0) {
			ret = ksceSblFwLoaderLoad(1, (uint8_t *)h + off, firmware[i].max, &size);
			unlock = ksceSblFwLoaderUnlock();
			if (ret >= 0)
				ret = unlock;
		}
		if (ret < 0 || size == 0 || size > firmware[i].max) {
			LOG("Android: the Vita OS did not load %s: 0x%08X, %u bytes\n",
			    firmware[i].module, ret, size);
			write_log(dir);
			return -1;
		}
		strncpy(f->name, firmware[i].name, sizeof(f->name) - 1);
		f->offset = off;
		f->size = size;
		LOG("Android: %s from %s, %u bytes\n", f->name, firmware[i].module, size);
		off += (size + 0xfff) & ~0xfffu;
	}
	h->nr_firmware = i;
	h->size = off;
	write_log(dir);
	return 0;
}

/*
 * The disks as files on cards[i]: 0 when the card is there, holds ux0 and its sectors are what
 * the files read through ux0 (h->card is set by the caller).
 */
static int resolve_disks(const char *dir, struct vita_handoff *h, unsigned i)
{
	int ret = -1;

	h->nr_disks = 0;
	h->nr_extents = 0;
	memset(h->disks, 0, sizeof(h->disks));
	card = ksceIoOpen(cards[i].device, SCE_O_RDONLY, 0);
	if (card < 0) {
		LOG("Android: %s (%s) is not there: 0x%08X\n", cards[i].name, cards[i].device, card);
		return -1;
	}
	LOG("Android: looking for %s on %s\n", dir, cards[i].name);
	fat_buf_sector = 0xffffffff;
	/* a probe's results file stands in for the Android disks, which are then optional */
	if (find_ux0(cards[i].name) == 0 &&
	    add_disk(h, dir, "results.bin", "results", 0) == 0 &&
	    add_emmc(h, dir, h->nr_disks == 0) == 0 &&
	    add_disk(h, dir, "sdcard", "sdcard", 0) == 0)
		ret = 0;
	ksceIoClose(card);
	card = -1;
	return ret;
}

int android_handoff(const char *dir, struct vita_handoff *h, unsigned max_size)
{
	int ret = -1, found = -1;
	unsigned i;

	if (max_size < sizeof(*h) + VITA_HANDOFF_MAX_EXTENTS * sizeof(h->extents[0]))
		return -1;
	memset(h, 0, sizeof(*h));
	h->magic = VITA_HANDOFF_MAGIC;
	h->version = VITA_HANDOFF_VERSION;
	read_cmdline(dir, h);

	/* what the raw reads below see must be what the file system has written */
	LOG("Android: sync ux0: 0x%08X\n", ksceIoSync("ux0:", 0));
	for (i = 0; i < NR_CARDS; i++) {
		if (resolve_disks(dir, h, i) < 0)
			continue;
		if (found >= 0) {
			LOG("Android: %s and %s both hold %s's files: remove one copy\n",
			    cards[found].name, cards[i].name, dir);
			found = -1;
			break;
		}
		found = (int)i;
	}
	/* the last card tried left its disks in h */
	if (found >= 0 && found != (int)i - 1 && resolve_disks(dir, h, (unsigned)found) < 0)
		found = -1;
	if (found >= 0) {
		/* vol is the last card's resolved, found's */
		h->card = cards[found].card;
		h->ux0 = vol.start;
		LOG("Android: ux0 is on %s\n", cards[found].name);
		ret = 0;
	} else {
		h->nr_disks = 0;
		h->nr_extents = 0;
	}

	h->size = sizeof(*h) + h->nr_extents * sizeof(h->extents[0]);
	LOG("Android: %s\n", ret ? "not booting" : "handoff ready");
	write_log(dir);
	return ret;
}
