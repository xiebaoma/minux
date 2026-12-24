#include <minux/buddy.h>
#include <minux/page.h>
#include <minux/slab.h>
#include <minux/spinlock.h>
#include <minux/string.h>
#include "page_internal.h"

/*
 * Small objects use power-of-two size classes from 16 bytes up to PAGE_SIZE/4.
 * Each slab is an order-0 page dedicated to a single size class with its
 * struct slab header embedded at page start; capping at a quarter page ensures
 * at least three object slots fit in every slab.
 */
#define SLAB_MIN_SHIFT 4
#define SLAB_MAX_SHIFT (PAGE_SHIFT - 2)
#define SLAB_MIN_SIZE  (1UL << SLAB_MIN_SHIFT)
#define SLAB_MAX_SIZE  (1UL << SLAB_MAX_SHIFT)
#define SLAB_BITMAP_WORDS ((PAGE_SIZE / SLAB_MIN_SIZE + 63) / 64)

/*
 * Per-size-class cache. Only slabs with at least one free slot stay on
 * @partial; full slabs are unlinked (located via virt_to_page() on free) and
 * empty slabs are returned immediately to the buddy allocator.
 */
struct kmalloc_cache {
	struct list_head partial;
	size_t size;
	unsigned int capacity;
};

/* Intrusive freelist node stored in the first bytes of a free object slot. */
struct free_object {
	struct free_object *next;
};

/*
 * In-page slab descriptor located at page_address(page) of an order-0
 * PAGE_OWNER_SLAB page. All slots in the page share @cache->size.
 */
struct slab {
	struct list_head link;
	struct kmalloc_cache *cache;
	struct free_object *freelist;
	unsigned int inuse;
	/* Allocation bitmap used by kfree() to detect double frees. */
	u64 allocated[SLAB_BITMAP_WORDS];
};

_Static_assert(sizeof(struct slab) <= SLAB_MAX_SIZE,
	       "slab header must fit in a quarter page");
_Static_assert(sizeof(struct free_object) <= SLAB_MIN_SIZE,
	       "free list link must fit in the smallest object");

static struct kmalloc_cache caches[SLAB_MAX_SHIFT - SLAB_MIN_SHIFT + 1];
static size_t slab_active_objects;
static bool slab_ready;
/*
 * Protects all cache lists, slab headers, and slab_active_objects.
 * Lock ordering when growing or reclaiming pages is slab_lock -> buddy_lock.
 */
static struct spinlock slab_lock = SPINLOCK_INIT;

void slab_init(void)
{
	if (slab_ready)
		return;
	for (unsigned int i = 0; i < sizeof(caches) / sizeof(caches[0]); i++) {
		struct kmalloc_cache *cache = &caches[i];

		cache->size = 1UL << (SLAB_MIN_SHIFT + i);
		cache->capacity = (PAGE_SIZE - sizeof(struct slab)) / cache->size;
		INIT_LIST_HEAD(&cache->partial);
	}
	slab_ready = true;
}

static char *slab_objects(struct slab *slab)
{
	/*
	 * Pack slots backward from the end of the page so every slot is
	 * naturally aligned to cache->size (a power of two dividing PAGE_SIZE),
	 * placing any padding between struct slab and slot 0.
	 */
	return (char *)slab + PAGE_SIZE - slab->cache->capacity * slab->cache->size;
}

static struct slab *new_slab(struct kmalloc_cache *cache)
{
	struct page *page = alloc_pages(0);
	struct slab *slab;
	char *objects;

	if (!page)
		return NULL;
	slab = page_address(page);
	memset(slab, 0, sizeof(*slab));
	slab->cache = cache;
	objects = slab_objects(slab);
	/* Push in reverse so initial allocations hand out slots in order. */
	for (unsigned int i = cache->capacity; i > 0; i--) {
		struct free_object *object = (void *)(objects + (i - 1) * cache->size);

		object->next = slab->freelist;
		slab->freelist = object;
	}
	page->owner = PAGE_OWNER_SLAB;
	list_add(&slab->link, &cache->partial);
	return slab;
}

/*
 * Requests larger than SLAB_MAX_SIZE bypass slab caches and take a contiguous
 * 2^order block directly from buddy.
 */
static void *alloc_large(size_t size)
{
	unsigned int order = 0;
	struct page *page;

	/*
	 * Derive the minimum order from (size - 1) / PAGE_SIZE to avoid
	 * integer overflow when rounding @size up to whole pages.
	 */
	for (size_t pages = (size - 1) / PAGE_SIZE; pages; pages >>= 1)
		order++;
	page = alloc_pages(order);
	if (!page)
		return NULL;
	/*
	 * Distinguish kmalloc-owned blocks from direct alloc_pages() callers
	 * so kfree() ignores PAGE_OWNER_BUDDY pages and get_page()/put_page()
	 * reject kmalloc() allocations.
	 */
	page->owner = PAGE_OWNER_KMALLOC;
	return page_address(page);
}

/* Caller validates 0 < size <= SLAB_MAX_SIZE and holds slab_lock. */
static void *alloc_small(size_t size)
{
	struct kmalloc_cache *cache = caches;
	struct slab *slab;
	struct free_object *object;
	unsigned int slot;

	while (cache->size < size)
		cache++;
	if (list_empty(&cache->partial)) {
		slab = new_slab(cache);
		if (!slab)
			return NULL;
	} else {
		slab = list_first_entry(&cache->partial, struct slab, link);
	}

	object = slab->freelist;
	slab->freelist = object->next;
	slot = ((char *)object - slab_objects(slab)) / cache->size;
	slab->allocated[slot / 64] |= 1ULL << (slot % 64);
	slab->inuse++;
	slab_active_objects++;
	/* Unlink once full so cache->partial only holds slabs with free slots. */
	if (!slab->freelist)
		list_del(&slab->link);
	return object;
}

void *kmalloc(size_t size)
{
	unsigned long flags;
	void *ptr;

	if (!slab_ready || !size)
		return NULL;
	flags = spin_lock_irqsave(&slab_lock);
	if (size > SLAB_MAX_SIZE)
		ptr = alloc_large(size);
	else
		ptr = alloc_small(size);
	spin_unlock_irqrestore(&slab_lock, flags);
	return ptr;
}

void *kzalloc(size_t size)
{
	void *ptr = kmalloc(size);

	/*
	 * kmalloc() returns dirty memory (stale freelist links or prior object
	 * data); zero-fill only the caller-requested @size bytes.
	 */
	if (ptr)
		memset(ptr, 0, size);
	return ptr;
}

static void free_object(struct page *page, struct slab *slab, const void *ptr)
{
	struct kmalloc_cache *cache = slab->cache;
	uintptr_t offset = (uintptr_t)ptr - (uintptr_t)slab_objects(slab);
	struct free_object *object;
	unsigned int slot;
	u64 mask;

	/* Reject pointers into the slab header/padding or inside a slot. */
	if (offset >= cache->capacity * cache->size || offset % cache->size)
		return;
	slot = offset / cache->size;
	mask = 1ULL << (slot % 64);
	/* Verify the slot is currently live before relinking to avoid cycles. */
	if (!(slab->allocated[slot / 64] & mask))
		return;

	slab->allocated[slot / 64] &= ~mask;
	/* Re-expose a previously full slab on cache->partial. */
	if (!slab->freelist)
		list_add(&slab->link, &cache->partial);
	object = (void *)ptr;
	object->next = slab->freelist;
	slab->freelist = object;
	slab_active_objects--;
	/* Reclaim empty slabs immediately rather than caching empty pages. */
	if (--slab->inuse == 0) {
		list_del(&slab->link);
		free_pages(page, 0);
	}
}

void kfree(const void *ptr)
{
	struct page *page;
	unsigned long flags;
	void *base;

	if (!ptr)
		return;
	page = virt_to_page(ptr);
	if (!page)
		return;

	flags = spin_lock_irqsave(&slab_lock);
	/* Ignore free, reserved, and multi-page tail descriptors. */
	if (page->state != PAGE_ALLOCATED_HEAD)
		goto out_unlock;
	/*
	 * @page points into page_map, whereas @base is the page-aligned kernel
	 * direct-map address where struct slab or a large allocation starts.
	 */
	base = page_address(page);
	if (page->owner == PAGE_OWNER_SLAB)
		free_object(page, base, ptr);
	else if (page->owner == PAGE_OWNER_KMALLOC && ptr == base)
		free_pages(page, page->order);

out_unlock:
	spin_unlock_irqrestore(&slab_lock, flags);
}

size_t slab_allocated_objects(void)
{
	unsigned long flags = spin_lock_irqsave(&slab_lock);
	size_t active = slab_active_objects;

	spin_unlock_irqrestore(&slab_lock, flags);
	return active;
}
