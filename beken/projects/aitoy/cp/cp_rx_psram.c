/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * The CP gives every frame the radio receives an lwIP buffer and holds it until the AP has taken the frame, and
 * while block-ack reordering waits for a missing one. From the CP's small SRAM heap those buffers run out under a
 * fast download and frames are dropped; from its PSRAM heap they don't (CONFIG_LWIP_MEM_MAX_RX_SIZE in the CP's
 * defconfig sizes them). cp_lwip_mem.h routes lwIP's receive allocations here; everything else stays in SRAM.
 */
#include <stddef.h>
#include <stdint.h>

extern void *psram_malloc(size_t size);
extern void *os_sram_malloc(size_t size);

#define MEM_TYPE_RX 2   /* lwIP's mem_malloc_trx() type for received frames */

/* Clean and invalidate a range of the CP's data cache (SCB DCCIMVAC), so the radio's DMA and the cache agree; a
 * no-op with the cache off. */
static void dcache_drop(void *va, size_t n)
{
	if (!((*(volatile uint32_t *)0xE000ED14u) & (1u << 16))) {   /* SCB->CCR.DC */
		return;
	}
	uintptr_t a = (uintptr_t)va & ~31u, end = (uintptr_t)va + n;
	__asm volatile("dsb" ::: "memory");
	for (; a < end; a += 32) {
		*(volatile uint32_t *)0xE000EF70u = (uint32_t)a;
	}
	__asm volatile("dsb\n isb" ::: "memory");
}

void *cp_lwip_malloc(size_t n, uint8_t type)
{
	if (type == MEM_TYPE_RX) {
		void *p = psram_malloc(n);
		if (p) {
			dcache_drop(p, n);
			return p;
		}
	}
	return os_sram_malloc(n);
}
