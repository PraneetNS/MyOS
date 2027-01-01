#ifndef PMM_H
#define PMM_H

#include <stdint.h>
#include <stddef.h>

#define FRAME_SIZE 4096

void     pmm_init(uint64_t mb_info_addr);
uint64_t pmm_alloc_frame(void);
uint64_t pmm_alloc_frame_high(void);
int pmm_plenty(void); /* so much is free that caches may grow */   /* returns physical address of a free 4KB frame with refcount=1, or 0 */
uint64_t pmm_alloc_contiguous_frames(size_t count);
uint64_t pmm_alloc_agent_frame(int agent_id, const char* detail);
int      pmm_frame_agent_id(uint64_t phys_addr);
uint64_t pmm_alloc_frame_low(void); /* allocates a frame guaranteed below 4GB for legacy virtio DMA */
void     pmm_free_frame(uint64_t phys_addr);
void     pmm_free_contiguous_frames(uint64_t phys_addr, size_t count);
void     pmm_ref(uint64_t phys_addr);
void     pmm_unref(uint64_t phys_addr);
void     pmm_cache(uint64_t phys_addr);        /* these and pmm_forgive_cached: for the page cache, see pmm.c */
void     pmm_uncache(uint64_t phys_addr);
int      pmm_charge_cached(uint64_t phys_addr, int agent_id);
void     pmm_forgive_cached(uint64_t phys_addr, int agent_id);
void     pmm_pin(uint64_t phys_addr);          /* keep a frame for ever, however often it is mapped */
int      pmm_can_allocate(uint64_t count);
void     pmm_set_emergency(int on);            /* allow use of the last few frames; interrupts must be off */
uint16_t pmm_refcount(uint64_t phys_addr);
uint64_t pmm_free_count(void);
uint64_t pmm_free_frame_count(void); /* backwards compatibility */
uint64_t pmm_total_count(void);
int      pmm_is_ram(uint64_t phys_addr);

#endif
