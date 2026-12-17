// SPDX-License-Identifier: GPL-2.0
/*
 * Deduplication of zram objects.
 *
 * Copyright (C) 2017 Joonsoo Kim
 *
 * Based on "zram: implement deduplication in zram" and its follow-ups by
 * Joonsoo Kim, Charan Teja Reddy and Park Ju Hyung, reworked for the
 * multi-comp and LRU writeback zram of this tree.
 */

#include <linux/crc32.h>
#include <linux/genhd.h>
#include <linux/highmem.h>
#include <linux/log2.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "zram_drv.h"

/* One bucket will contain 128 pages theoretically */
#define ZRAM_HASH_SHIFT		7
#define ZRAM_HASH_SIZE_MIN	(1 << 10)
#define ZRAM_HASH_SIZE_MAX	(1 << 20)

u64 zram_dedup_dup_size(struct zram *zram)
{
	return (u64)atomic64_read(&zram->stats.dup_data_size);
}

u64 zram_dedup_meta_size(struct zram *zram)
{
	return (u64)atomic64_read(&zram->stats.meta_data_size);
}

static u32 zram_dedup_checksum(const void *mem)
{
	return __crc32c_le(0, mem, PAGE_SIZE);
}

static struct zram_hash *zram_dedup_bucket(struct zram *zram, u32 checksum)
{
	return &zram->hash[checksum & (zram->hash_size - 1)];
}

struct zram_entry *zram_entry_alloc(struct zram *zram, gfp_t gfp)
{
	struct zram_entry *entry;

	entry = kmem_cache_zalloc(zram->entry_cache,
			gfp & ~(__GFP_HIGHMEM | __GFP_MOVABLE));
	if (!entry)
		return NULL;

	RB_CLEAR_NODE(&entry->rb_node);
	entry->refcount = 1;
	atomic64_add(sizeof(*entry), &zram->stats.meta_data_size);

	return entry;
}

void zram_entry_discard(struct zram *zram, struct zram_entry *entry)
{
	if (!entry)
		return;

	kmem_cache_free(zram->entry_cache, entry);
	atomic64_sub(sizeof(*entry), &zram->stats.meta_data_size);
}

void zram_entry_init(struct zram_entry *entry, unsigned long handle,
		     u32 len, u8 prio)
{
	entry->handle = handle;
	entry->len = len;
	entry->prio = prio;
}

/* Hashed entries can gain owners, unhashed ones never have more than one. */
bool zram_entry_hashed(struct zram_entry *entry)
{
	return !RB_EMPTY_NODE(&entry->rb_node);
}

bool zram_entry_shared(struct zram_entry *entry)
{
	return zram_entry_hashed(entry) && READ_ONCE(entry->refcount) > 1;
}

void zram_dedup_insert(struct zram *zram, struct zram_entry *new,
		       u32 checksum)
{
	struct zram_hash *hash;
	struct rb_root *rb_root;
	struct rb_node **rb_node, *parent = NULL;
	struct zram_entry *entry;

	new->checksum = checksum;
	hash = zram_dedup_bucket(zram, checksum);
	rb_root = &hash->rb_root;

	spin_lock(&hash->lock);
	rb_node = &rb_root->rb_node;
	while (*rb_node) {
		parent = *rb_node;
		entry = rb_entry(parent, struct zram_entry, rb_node);
		if (checksum > entry->checksum)
			rb_node = &parent->rb_right;
		else
			rb_node = &parent->rb_left;
	}

	rb_link_node(&new->rb_node, parent, rb_node);
	rb_insert_color(&new->rb_node, rb_root);
	spin_unlock(&hash->lock);
}

static bool zram_dedup_match(struct zram *zram, struct zram_entry *entry,
			     const void *mem)
{
	bool match = false;
	void *cmem;
	struct zcomp *comp;
	struct zcomp_strm *zstrm;

	if (entry->len == PAGE_SIZE) {
		cmem = zs_map_object(zram->mem_pool, entry->handle, ZS_MM_RO);
		match = !memcmp(mem, cmem, PAGE_SIZE);
		zs_unmap_object(zram->mem_pool, entry->handle);
		return match;
	}

	comp = zram_get_comp(zram, entry->prio);
	zstrm = zcomp_stream_get(comp);
	cmem = zs_map_object(zram->mem_pool, entry->handle, ZS_MM_RO);
	if (!zcomp_decompress(zstrm, cmem, entry->len, zstrm->buffer))
		match = !memcmp(mem, zstrm->buffer, PAGE_SIZE);
	zs_unmap_object(zram->mem_pool, entry->handle);
	zcomp_stream_put(comp);

	return match;
}

/* Returns true when the caller dropped the last reference. */
static bool zram_dedup_put(struct zram *zram, struct zram_entry *entry)
{
	struct zram_hash *hash;
	bool last;

	if (!zram_entry_hashed(entry))
		return true;

	hash = zram_dedup_bucket(zram, entry->checksum);

	spin_lock(&hash->lock);
	last = !--entry->refcount;
	if (last)
		rb_erase(&entry->rb_node, &hash->rb_root);
	else
		atomic64_sub(entry->len, &zram->stats.dup_data_size);
	spin_unlock(&hash->lock);

	return last;
}

/*
 * Drop one reference. The compressed object and the entry go away with the
 * last one. Returns true if that was the case.
 */
bool zram_entry_free(struct zram *zram, struct zram_entry *entry)
{
	if (!zram_dedup_put(zram, entry))
		return false;

	zs_free(zram->mem_pool, entry->handle);
	atomic64_sub(entry->len, &zram->stats.compr_data_size);
	zram_entry_discard(zram, entry);

	return true;
}

static struct zram_entry *zram_dedup_get(struct zram *zram, const void *mem,
					 u32 checksum)
{
	struct zram_hash *hash = zram_dedup_bucket(zram, checksum);
	struct zram_entry *entry = NULL, *tmp, *prev = NULL;
	struct rb_node *rb_node;

	spin_lock(&hash->lock);
	rb_node = hash->rb_root.rb_node;
	while (rb_node) {
		tmp = rb_entry(rb_node, struct zram_entry, rb_node);
		if (checksum == tmp->checksum) {
			entry = tmp;
			break;
		}

		if (checksum < tmp->checksum)
			rb_node = rb_node->rb_left;
		else
			rb_node = rb_node->rb_right;
	}

	if (!entry) {
		spin_unlock(&hash->lock);
		return NULL;
	}

	/* equal checksums are linked to the left, start at the first one */
	while ((rb_node = rb_prev(&entry->rb_node))) {
		tmp = rb_entry(rb_node, struct zram_entry, rb_node);
		if (tmp->checksum != checksum)
			break;

		entry = tmp;
	}

	for (;;) {
		entry->refcount++;
		atomic64_add(entry->len, &zram->stats.dup_data_size);
		spin_unlock(&hash->lock);

		if (prev)
			zram_entry_free(zram, prev);

		if (zram_dedup_match(zram, entry, mem))
			return entry;

		/* our reference keeps entry linked, so rb_next is stable */
		spin_lock(&hash->lock);
		rb_node = rb_next(&entry->rb_node);
		if (!rb_node)
			break;

		tmp = rb_entry(rb_node, struct zram_entry, rb_node);
		if (tmp->checksum != checksum)
			break;

		prev = entry;
		entry = tmp;
	}
	spin_unlock(&hash->lock);
	zram_entry_free(zram, entry);

	return NULL;
}

struct zram_entry *zram_dedup_find(struct zram *zram, struct page *page,
				   u32 *checksum)
{
	void *mem;
	struct zram_entry *entry;

	mem = kmap_atomic(page);
	*checksum = zram_dedup_checksum(mem);

	entry = zram_dedup_get(zram, mem, *checksum);
	kunmap_atomic(mem);

	return entry;
}

int zram_dedup_init(struct zram *zram, size_t num_pages)
{
	size_t i;
	char name[32];

	if (!zram->use_dedup)
		return 0;

	zram->hash_size = num_pages >> ZRAM_HASH_SHIFT;
	zram->hash_size = clamp_t(size_t, zram->hash_size,
				  ZRAM_HASH_SIZE_MIN, ZRAM_HASH_SIZE_MAX);
	zram->hash_size = roundup_pow_of_two(zram->hash_size);
	zram->hash = vzalloc(array_size(zram->hash_size,
					sizeof(struct zram_hash)));
	if (!zram->hash) {
		pr_err("Error allocating zram entry hash\n");
		return -ENOMEM;
	}

	snprintf(name, sizeof(name), "zram_entry_%s", zram->disk->disk_name);
	zram->entry_cache = kmem_cache_create(name, sizeof(struct zram_entry),
					      0, 0, NULL);
	if (!zram->entry_cache) {
		pr_err("Error allocating zram entry cache\n");
		vfree(zram->hash);
		zram->hash = NULL;
		zram->hash_size = 0;
		return -ENOMEM;
	}

	for (i = 0; i < zram->hash_size; i++) {
		spin_lock_init(&zram->hash[i].lock);
		zram->hash[i].rb_root = RB_ROOT;
	}

	zram->dedup_active = true;

	return 0;
}

void zram_dedup_fini(struct zram *zram)
{
	zram->dedup_active = false;
	vfree(zram->hash);
	zram->hash = NULL;
	zram->hash_size = 0;
	kmem_cache_destroy(zram->entry_cache);
	zram->entry_cache = NULL;
}
