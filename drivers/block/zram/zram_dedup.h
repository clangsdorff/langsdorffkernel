/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ZRAM_DEDUP_H_
#define _ZRAM_DEDUP_H_

#ifdef CONFIG_ZRAM_DEDUP

static inline bool zram_dedup_active(struct zram *zram)
{
	return zram->dedup_active;
}

u64 zram_dedup_dup_size(struct zram *zram);
u64 zram_dedup_meta_size(struct zram *zram);

struct zram_entry *zram_entry_alloc(struct zram *zram, gfp_t gfp);
void zram_entry_discard(struct zram *zram, struct zram_entry *entry);
void zram_entry_init(struct zram_entry *entry, unsigned long handle,
		     u32 len, u8 prio);
bool zram_entry_free(struct zram *zram, struct zram_entry *entry);
bool zram_entry_shared(struct zram_entry *entry);
bool zram_entry_hashed(struct zram_entry *entry);

struct zram_entry *zram_dedup_find(struct zram *zram, struct page *page,
				   u32 *checksum);
void zram_dedup_insert(struct zram *zram, struct zram_entry *new,
		       u32 checksum);

int zram_dedup_init(struct zram *zram, size_t num_pages);
void zram_dedup_fini(struct zram *zram);

#else

static inline bool zram_dedup_active(struct zram *zram) { return false; }

static inline u64 zram_dedup_dup_size(struct zram *zram) { return 0; }
static inline u64 zram_dedup_meta_size(struct zram *zram) { return 0; }

static inline struct zram_entry *zram_entry_alloc(struct zram *zram, gfp_t gfp)
{
	return NULL;
}
static inline void zram_entry_discard(struct zram *zram,
				      struct zram_entry *entry) { }
static inline void zram_entry_init(struct zram_entry *entry,
				   unsigned long handle, u32 len, u8 prio) { }
static inline bool zram_entry_free(struct zram *zram, struct zram_entry *entry)
{
	return true;
}
static inline bool zram_entry_shared(struct zram_entry *entry)
{
	return false;
}
static inline bool zram_entry_hashed(struct zram_entry *entry)
{
	return false;
}

static inline struct zram_entry *zram_dedup_find(struct zram *zram,
						 struct page *page,
						 u32 *checksum)
{
	return NULL;
}
static inline void zram_dedup_insert(struct zram *zram,
				     struct zram_entry *new, u32 checksum) { }

static inline int zram_dedup_init(struct zram *zram, size_t num_pages)
{
	return 0;
}
static inline void zram_dedup_fini(struct zram *zram) { }

#endif /* CONFIG_ZRAM_DEDUP */

#endif /* _ZRAM_DEDUP_H_ */
