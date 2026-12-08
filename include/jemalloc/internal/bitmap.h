#ifndef JEMALLOC_INTERNAL_BITMAP_H
#define JEMALLOC_INTERNAL_BITMAP_H

#include "jemalloc/internal/jemalloc_preamble.h"
#include "jemalloc/internal/bit_util.h"
#include "jemalloc/internal/sc.h"

/*
 * Pointer-sized, as 32-bit groups (long on LLP64) would give 4 KiB-page slabs
 * a tree bitmap and push edata_t past EDATA_ALIGNMENT.
 */
typedef size_t bitmap_t;
#define LG_SIZEOF_BITMAP LG_SIZEOF_PTR

/* Maximum bitmap bit count is 2^LG_BITMAP_MAXBITS. */
#if SC_LG_SLAB_MAXREGS_MAX > LG_CEIL(SC_NSIZES)
/* Maximum bitmap bit count is determined by maximum regions per slab. */
#	define LG_BITMAP_BITS SC_LG_SLAB_MAXREGS
#	define LG_BITMAP_MAXBITS SC_LG_SLAB_MAXREGS_MAX
#else
/* Maximum bitmap bit count is determined by number of extent size classes. */
#	define LG_BITMAP_BITS LG_CEIL(SC_NSIZES)
#	define LG_BITMAP_MAXBITS LG_CEIL(SC_NSIZES)
#endif
/*
 * Bits a bitmap can hold for the page size this process booted with.  Equals
 * BITMAP_MAXBITS unless a dynamic page size is in use, where MAXBITS is sized
 * for MAX_LG_PAGE.  Use this, not MAXBITS, for any runtime capacity decision.
 */
#define BITMAP_BITS (ZU(1) << LG_BITMAP_BITS)
#define BITMAP_MAXBITS (ZU(1) << LG_BITMAP_MAXBITS)

/* Number of bits per group. */
#define LG_BITMAP_GROUP_NBITS (LG_SIZEOF_BITMAP + 3)
#define BITMAP_GROUP_NBITS (1U << LG_BITMAP_GROUP_NBITS)
#define BITMAP_GROUP_NBITS_MASK (BITMAP_GROUP_NBITS - 1)

/*
 * Do some analysis on how big the bitmap is before we use a tree.  For a brute
 * force linear search, if we would have to call ffs_zu() more than 2^3 times,
 * use a tree instead.
 */
#if LG_BITMAP_MAXBITS - LG_BITMAP_GROUP_NBITS > 3
#	define BITMAP_USE_TREE
#endif

/* Number of groups required to store a given number of bits. */
#define BITMAP_BITS2GROUPS(nbits)                                              \
	(((nbits) + BITMAP_GROUP_NBITS_MASK) >> LG_BITMAP_GROUP_NBITS)

/*
 * Number of groups required at a particular level for a given number of bits.
 */
#define BITMAP_GROUPS_L0(nbits) BITMAP_BITS2GROUPS(nbits)
#define BITMAP_GROUPS_L1(nbits) BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS(nbits))
#define BITMAP_GROUPS_L2(nbits)                                                \
	BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS((nbits))))
#define BITMAP_GROUPS_L3(nbits)                                                \
	BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS(                                 \
	    BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS((nbits)))))
#define BITMAP_GROUPS_L4(nbits)                                                \
	BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS(              \
	    BITMAP_BITS2GROUPS(BITMAP_BITS2GROUPS((nbits))))))

/*
 * Assuming the number of levels, number of groups required for a given number
 * of bits.
 */
#define BITMAP_GROUPS_1_LEVEL(nbits) BITMAP_GROUPS_L0(nbits)
#define BITMAP_GROUPS_2_LEVEL(nbits)                                           \
	(BITMAP_GROUPS_1_LEVEL(nbits) + BITMAP_GROUPS_L1(nbits))
#define BITMAP_GROUPS_3_LEVEL(nbits)                                           \
	(BITMAP_GROUPS_2_LEVEL(nbits) + BITMAP_GROUPS_L2(nbits))
#define BITMAP_GROUPS_4_LEVEL(nbits)                                           \
	(BITMAP_GROUPS_3_LEVEL(nbits) + BITMAP_GROUPS_L3(nbits))
#define BITMAP_GROUPS_5_LEVEL(nbits)                                           \
	(BITMAP_GROUPS_4_LEVEL(nbits) + BITMAP_GROUPS_L4(nbits))

/*
 * Maximum number of groups required to support LG_BITMAP_MAXBITS.
 */
#ifdef BITMAP_USE_TREE

#	if LG_BITMAP_MAXBITS <= LG_BITMAP_GROUP_NBITS
#		define BITMAP_GROUPS(nbits) BITMAP_GROUPS_1_LEVEL(nbits)
#		define BITMAP_GROUPS_MAX BITMAP_GROUPS_1_LEVEL(BITMAP_MAXBITS)
#	elif LG_BITMAP_MAXBITS <= LG_BITMAP_GROUP_NBITS * 2
#		define BITMAP_GROUPS(nbits) BITMAP_GROUPS_2_LEVEL(nbits)
#		define BITMAP_GROUPS_MAX BITMAP_GROUPS_2_LEVEL(BITMAP_MAXBITS)
#	elif LG_BITMAP_MAXBITS <= LG_BITMAP_GROUP_NBITS * 3
#		define BITMAP_GROUPS(nbits) BITMAP_GROUPS_3_LEVEL(nbits)
#		define BITMAP_GROUPS_MAX BITMAP_GROUPS_3_LEVEL(BITMAP_MAXBITS)
#	elif LG_BITMAP_MAXBITS <= LG_BITMAP_GROUP_NBITS * 4
#		define BITMAP_GROUPS(nbits) BITMAP_GROUPS_4_LEVEL(nbits)
#		define BITMAP_GROUPS_MAX BITMAP_GROUPS_4_LEVEL(BITMAP_MAXBITS)
#	elif LG_BITMAP_MAXBITS <= LG_BITMAP_GROUP_NBITS * 5
#		define BITMAP_GROUPS(nbits) BITMAP_GROUPS_5_LEVEL(nbits)
#		define BITMAP_GROUPS_MAX BITMAP_GROUPS_5_LEVEL(BITMAP_MAXBITS)
#	else
#		error "Unsupported bitmap size"
#	endif

/*
 * Maximum number of levels possible.  This could be statically computed based
 * on LG_BITMAP_MAXBITS:
 *
 * #define BITMAP_MAX_LEVELS \
 *     (LG_BITMAP_MAXBITS / LG_SIZEOF_BITMAP) \
 *     + !!(LG_BITMAP_MAXBITS % LG_SIZEOF_BITMAP)
 *
 * However, that would not allow the generic BITMAP_INFO_INITIALIZER() macro, so
 * instead hardcode BITMAP_MAX_LEVELS to the largest number supported by the
 * various cascading macros.  The only additional cost this incurs is some
 * unused trailing entries in bitmap_info_t structures; the bitmaps themselves
 * are not impacted.
 */
#	define BITMAP_MAX_LEVELS 5

#	define BITMAP_INFO_INITIALIZER(nbits)                                 \
		{                                                              \
			/* nbits. */                                           \
			nbits, /* nlevels. */                                  \
			    (BITMAP_GROUPS_L0(nbits)                           \
			        > BITMAP_GROUPS_L1(nbits))                     \
			    + (BITMAP_GROUPS_L1(nbits)                         \
			        > BITMAP_GROUPS_L2(nbits))                     \
			    + (BITMAP_GROUPS_L2(nbits)                         \
			        > BITMAP_GROUPS_L3(nbits))                     \
			    + (BITMAP_GROUPS_L3(nbits)                         \
			        > BITMAP_GROUPS_L4(nbits))                     \
			    + 1, /* levels. */                                 \
			{                                                      \
				{0}, {BITMAP_GROUPS_L0(nbits)},                \
				    {BITMAP_GROUPS_L1(nbits)                   \
				        + BITMAP_GROUPS_L0(nbits)},            \
				    {BITMAP_GROUPS_L2(nbits)                   \
				        + BITMAP_GROUPS_L1(nbits)              \
				        + BITMAP_GROUPS_L0(nbits)},            \
				    {BITMAP_GROUPS_L3(nbits)                   \
				        + BITMAP_GROUPS_L2(nbits)              \
				        + BITMAP_GROUPS_L1(nbits)              \
				        + BITMAP_GROUPS_L0(nbits)},            \
				{                                              \
					BITMAP_GROUPS_L4(nbits)                \
					    + BITMAP_GROUPS_L3(nbits)          \
					    + BITMAP_GROUPS_L2(nbits)          \
					    + BITMAP_GROUPS_L1(nbits)          \
					    + BITMAP_GROUPS_L0(nbits)          \
				}                                              \
			}                                                      \
		}

#else /* BITMAP_USE_TREE */

#	define BITMAP_GROUPS(nbits) BITMAP_BITS2GROUPS(nbits)
#	define BITMAP_GROUPS_MAX BITMAP_BITS2GROUPS(BITMAP_MAXBITS)

#	define BITMAP_INFO_INITIALIZER(nbits)                                 \
		{                                                              \
			/* nbits. */                                           \
			nbits, /* ngroups. */                                  \
			    BITMAP_BITS2GROUPS(nbits)                          \
		}

#endif /* BITMAP_USE_TREE */

typedef struct bitmap_level_s {
	/* Offset of this level's groups within the array of groups. */
	size_t group_offset;
} bitmap_level_t;

typedef struct bitmap_info_s {
	/* Logical number of bits in bitmap (stored at bottom level). */
	size_t nbits;

#ifdef BITMAP_USE_TREE
	/* Number of levels necessary for nbits. */
	unsigned nlevels;

	/*
	 * Only the first (nlevels+1) elements are used, and levels are ordered
	 * bottom to top (e.g. the bottom level is stored in levels[0]).
	 */
	bitmap_level_t levels[BITMAP_MAX_LEVELS + 1];
#else  /* BITMAP_USE_TREE */
	/* Number of groups necessary for nbits. */
	size_t ngroups;
#endif /* BITMAP_USE_TREE */
} bitmap_info_t;

void   bitmap_init(bitmap_t *bitmap, const bitmap_info_t *binfo, bool fill);

/* Bytes of bitmap_t storage that binfo requires. */
size_t bitmap_size(const bitmap_info_t *binfo);

static inline bool
bitmap_full(const bitmap_t *bitmap, const bitmap_info_t *binfo) {
#ifdef BITMAP_USE_TREE
	size_t   rgoff = binfo->levels[binfo->nlevels].group_offset - 1;
	bitmap_t rg = bitmap[rgoff];
	/* The bitmap is full iff the root group is 0. */
	return (rg == 0);
#else
	size_t i;

	for (i = 0; i < binfo->ngroups; i++) {
		if (bitmap[i] != 0) {
			return false;
		}
	}
	return true;
#endif
}

static inline bool
bitmap_get(const bitmap_t *bitmap, const bitmap_info_t *binfo, size_t bit) {
	size_t   goff;
	bitmap_t g;

	assert(bit < binfo->nbits);
	goff = bit >> LG_BITMAP_GROUP_NBITS;
	g = bitmap[goff];
	return !(g & (ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK)));
}

static inline void
bitmap_group_set(
    bitmap_t *bitmap, const bitmap_info_t *binfo, size_t goff, bitmap_t g);

static inline void
bitmap_set(bitmap_t *bitmap, const bitmap_info_t *binfo, size_t bit) {
	size_t   goff;
	bitmap_t g;

	assert(bit < binfo->nbits);
	assert(!bitmap_get(bitmap, binfo, bit));
	goff = bit >> LG_BITMAP_GROUP_NBITS;
	g = bitmap[goff];
	assert(g & (ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK)));
	g ^= ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK);
	bitmap_group_set(bitmap, binfo, goff, g);
	assert(bitmap_get(bitmap, binfo, bit));
}

/*
 * Store g, which may have zero or more bits cleared from the existing
 * bottom-level group.  If no free regions remain, propagate the group's
 * fullness up the tree.
 */
static inline void
bitmap_group_set(
    bitmap_t *bitmap, const bitmap_info_t *binfo, size_t goff, bitmap_t g) {
	assert(goff < BITMAP_BITS2GROUPS(binfo->nbits));
	assert((g & ~bitmap[goff]) == 0);
	bitmap[goff] = g;
#ifdef BITMAP_USE_TREE
	/* Propagate group state transitions up the tree. */
	if (g == 0) {
		unsigned i;
		for (i = 1; i < binfo->nlevels; i++) {
			size_t bit = goff;
			goff = bit >> LG_BITMAP_GROUP_NBITS;
			bitmap_t *gp = &bitmap[binfo->levels[i].group_offset
			    + goff];
			g = *gp;
			assert(g & (ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK)));
			g ^= ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK);
			*gp = g;
			if (g != 0) {
				break;
			}
		}
	}
#endif
}

/* ffu: find first unset >= bit. */
static inline size_t
bitmap_ffu(const bitmap_t *bitmap, const bitmap_info_t *binfo, size_t min_bit) {
	assert(min_bit < binfo->nbits);

#ifdef BITMAP_USE_TREE
	size_t bit = 0;
	for (unsigned level = binfo->nlevels; level--;) {
		size_t   lg_bits_per_group = (LG_BITMAP_GROUP_NBITS
                    * (level + 1));
		bitmap_t group = bitmap[binfo->levels[level].group_offset
		    + (bit >> lg_bits_per_group)];
		unsigned group_nmask =
		    (unsigned)(((min_bit > bit) ? (min_bit - bit) : 0)
		        >> (lg_bits_per_group - LG_BITMAP_GROUP_NBITS));
		assert(group_nmask <= BITMAP_GROUP_NBITS);
		bitmap_t group_mask = ~((ZU(1) << group_nmask) - 1);
		bitmap_t group_masked = group & group_mask;
		if (group_masked == 0) {
			if (group == 0) {
				return binfo->nbits;
			}
			/*
			 * min_bit was preceded by one or more unset bits in
			 * this group, but there are no other unset bits in this
			 * group.  Try again starting at the first bit of the
			 * next sibling.  This will recurse at most once per
			 * non-root level.
			 */
			size_t sib_base = bit + (ZU(1) << lg_bits_per_group);
			assert(sib_base > min_bit);
			assert(sib_base > bit);
			if (sib_base >= binfo->nbits) {
				return binfo->nbits;
			}
			return bitmap_ffu(bitmap, binfo, sib_base);
		}
		bit += ((size_t)ffs_zu(group_masked))
		    << (lg_bits_per_group - LG_BITMAP_GROUP_NBITS);
	}
	assert(bit >= min_bit);
	assert(bit < binfo->nbits);
	return bit;
#else
	size_t   i = min_bit >> LG_BITMAP_GROUP_NBITS;
	bitmap_t g = bitmap[i]
	    & ~((ZU(1) << (min_bit & BITMAP_GROUP_NBITS_MASK)) - 1);
	size_t bit;
	while (1) {
		if (g != 0) {
			bit = ffs_zu(g);
			return (i << LG_BITMAP_GROUP_NBITS) + bit;
		}
		i++;
		if (i >= binfo->ngroups) {
			break;
		}
		g = bitmap[i];
	}
	return binfo->nbits;
#endif
}

/* sfu: set first unset. */
static inline size_t
bitmap_sfu(bitmap_t *bitmap, const bitmap_info_t *binfo) {
	size_t   bit;
	bitmap_t g;
	unsigned i;

	assert(!bitmap_full(bitmap, binfo));

#ifdef BITMAP_USE_TREE
	i = binfo->nlevels - 1;
	g = bitmap[binfo->levels[i].group_offset];
	bit = ffs_zu(g);
	while (i > 0) {
		i--;
		g = bitmap[binfo->levels[i].group_offset + bit];
		bit = (bit << LG_BITMAP_GROUP_NBITS) + ffs_zu(g);
	}
#else
	i = 0;
	g = bitmap[0];
	while (g == 0) {
		i++;
		g = bitmap[i];
	}
	bit = (i << LG_BITMAP_GROUP_NBITS) + ffs_zu(g);
#endif
	bitmap_set(bitmap, binfo, bit);
	return bit;
}

/*
 * Index of the first bottom-level group that has an unset bit.  The bitmap must
 * not be full, and all groups before goff must be full.  This lower bound avoids
 * rescanning full groups in a linear bitmap; a tree uses its summaries instead.
 */
static inline size_t
bitmap_ffu_group(
    const bitmap_t *bitmap, const bitmap_info_t *binfo, size_t goff) {
	assert(!bitmap_full(bitmap, binfo));

#ifdef BITMAP_USE_TREE
	goff = 0;
	for (unsigned i = binfo->nlevels - 1; i > 0; i--) {
		bitmap_t g = bitmap[binfo->levels[i].group_offset + goff];
		goff = (goff << LG_BITMAP_GROUP_NBITS) + ffs_zu(g);
	}
#else
	while (bitmap[goff] == 0) {
		goff++;
	}
#endif
	assert(bitmap[goff] != 0);
	return goff;
}

static inline void
bitmap_unset(bitmap_t *bitmap, const bitmap_info_t *binfo, size_t bit) {
	size_t    goff;
	bitmap_t *gp;
	bitmap_t  g;

	assert(bit < binfo->nbits);
	assert(bitmap_get(bitmap, binfo, bit));
	goff = bit >> LG_BITMAP_GROUP_NBITS;
	gp = &bitmap[goff];
	g = *gp;
#ifdef BITMAP_USE_TREE
	bool propagate = (g == 0);
#endif
	assert((g & (ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK))) == 0);
	g ^= ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK);
	*gp = g;
	assert(!bitmap_get(bitmap, binfo, bit));
#ifdef BITMAP_USE_TREE
	/* Propagate group state transitions up the tree. */
	if (propagate) {
		unsigned i;
		for (i = 1; i < binfo->nlevels; i++) {
			bit = goff;
			goff = bit >> LG_BITMAP_GROUP_NBITS;
			gp = &bitmap[binfo->levels[i].group_offset + goff];
			g = *gp;
			propagate = (g == 0);
			assert((g & (ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK)))
			    == 0);
			g ^= ZU(1) << (bit & BITMAP_GROUP_NBITS_MASK);
			*gp = g;
			if (!propagate) {
				break;
			}
		}
	}
#endif /* BITMAP_USE_TREE */
}

#endif /* JEMALLOC_INTERNAL_BITMAP_H */
