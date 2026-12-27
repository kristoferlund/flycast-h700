#include "addrspace.h"
#include "hw/aica/aica_if.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/elan.h"
#include "hw/sh4/dyna/blockmanager.h"
#include "hw/sh4/sh4_mem.h"
#include "oslib/oslib.h"
#include "oslib/virtmem.h"
#include <algorithm>
#include <cassert>
#include <mutex>
#include <vector>
#if defined(__linux__)
#include <unistd.h>
#endif

namespace addrspace
{

#define HANDLER_MAX 0x1F
#define HANDLER_COUNT (HANDLER_MAX+1)

//top registered handler
static handler lastRegisteredHandler;

//handler tables
static ReadMem8FP*   RF8[HANDLER_COUNT];
static WriteMem8FP*  WF8[HANDLER_COUNT];

static ReadMem16FP*  RF16[HANDLER_COUNT];
static WriteMem16FP* WF16[HANDLER_COUNT];

static ReadMem32FP*  RF32[HANDLER_COUNT];
static WriteMem32FP* WF32[HANDLER_COUNT];

//upper 8b of the address
static void* memInfo_ptr[0x100];

#define MAP_RAM_START_OFFSET  0
#define MAP_VRAM_START_OFFSET (MAP_RAM_START_OFFSET+RAM_SIZE)
#define MAP_ARAM_START_OFFSET (MAP_VRAM_START_OFFSET+VRAM_SIZE)
#define MAP_ERAM_START_OFFSET (MAP_ARAM_START_OFFSET+ARAM_SIZE)

void *readConst(u32 addr, bool& ismem, u32 sz)
{
	u32 page = addr >> 24;
	uintptr_t iirf = (uintptr_t)memInfo_ptr[page];
	void *ptr = (void *)(iirf & ~HANDLER_MAX);

	if (ptr == nullptr)
	{
		ismem = false;
		const uintptr_t id = iirf;
		switch (sz)
		{
		case 1:
			return (void *)RF8[id];
		case 2:
			return (void *)RF16[id];
		case 4:
			return (void *)RF32[id];
		default:
			die("Invalid size");
			return nullptr;
		}
	}
	else
	{
		ismem = true;
		// Only the low bits of iirf hold the mask shift. Shifting a 32-bit value by the
		// whole tagged pointer is undefined, and GCC 16 on 32-bit ARM drops the
		// address entirely (every access hits offset 0).
		addr <<= (iirf & HANDLER_MAX);
		addr >>= (iirf & HANDLER_MAX);

		return &(((u8 *)ptr)[addr]);
	}
}

void *writeConst(u32 addr, bool& ismem, u32 sz)
{
	u32 page = addr >> 24;
	uintptr_t iirf = (uintptr_t)memInfo_ptr[page];
	void *ptr = (void *)(iirf & ~HANDLER_MAX);

	if (ptr == nullptr)
	{
		ismem = false;
		const uintptr_t id = iirf;
		switch (sz)
		{
		case 1:
			return (void *)WF8[id];
		case 2:
			return (void *)WF16[id];
		case 4:
			return (void *)WF32[id];
		default:
			die("Invalid size");
			return nullptr;
		}
	}
	else
	{
		ismem = true;
		// Only the low bits of iirf hold the mask shift. Shifting a 32-bit value by the
		// whole tagged pointer is undefined, and GCC 16 on 32-bit ARM drops the
		// address entirely (every access hits offset 0).
		addr <<= (iirf & HANDLER_MAX);
		addr >>= (iirf & HANDLER_MAX);

		return &(((u8 *)ptr)[addr]);
	}
}

template<typename T>
T DYNACALL readt(u32 addr)
{
	constexpr u32 sz = sizeof(T);

	u32 page = addr >> 24;	//1 op, shift/extract
	uintptr_t iirf = (uintptr_t)memInfo_ptr[page]; //2 ops, insert + read [vmem table will be on reg ]
	void *ptr = (void *)(iirf & ~HANDLER_MAX);     //2 ops, and // 1 op insert

	if (likely(ptr != nullptr))
	{
		// Only the low bits of iirf hold the mask shift. Shifting a 32-bit value by the
		// whole tagged pointer is undefined, and GCC 16 on 32-bit ARM drops the
		// address entirely (every access hits offset 0).
		addr <<= (iirf & HANDLER_MAX);
		addr >>= (iirf & HANDLER_MAX);

		return *(T *)&((u8 *)ptr)[addr];
	}
	else
	{
		const u32 id = iirf;
		switch (sz)
		{
		case 1:
			return (T)RF8[id](addr);
		case 2:
			return (T)RF16[id](addr);
		case 4:
			return (T)RF32[id](addr);
		case 8:
			{
				T rv = RF32[id](addr);
				rv |= (T)((u64)RF32[id](addr + 4) << 32);
				return rv;
			}
		default:
			die("Invalid size");
			return 0;
		}
	}
}
template u8 DYNACALL readt<u8>(u32 addr);
template u16 DYNACALL readt<u16>(u32 addr);
template u32 DYNACALL readt<u32>(u32 addr);
template u64 DYNACALL readt<u64>(u32 addr);

template<typename T>
void DYNACALL writet(u32 addr, T data)
{
	constexpr u32 sz = sizeof(T);

	u32 page = addr>>24;
	uintptr_t iirf = (uintptr_t)memInfo_ptr[page];
	void *ptr = (void *)(iirf & ~HANDLER_MAX);

	if (likely(ptr != nullptr))
	{
		// Only the low bits of iirf hold the mask shift. Shifting a 32-bit value by the
		// whole tagged pointer is undefined, and GCC 16 on 32-bit ARM drops the
		// address entirely (every access hits offset 0).
		addr <<= (iirf & HANDLER_MAX);
		addr >>= (iirf & HANDLER_MAX);

		*(T *)&((u8 *)ptr)[addr] = data;
	}
	else
	{
		const u32 id = iirf;
		switch (sz)
		{
		case 1:
			WF8[id](addr,data);
			break;
		case 2:
			WF16[id](addr,data);
			break;
		case 4:
			WF32[id](addr,data);
			break;
		case 8:
			WF32[id](addr,(u32)data);
			WF32[id](addr+4,(u32)((u64)data>>32));
			break;
		default:
			die("Invalid size");
			break;
		}
	}
}
template void DYNACALL writet<u8>(u32 addr, u8 data);
template void DYNACALL writet<u16>(u32 addr, u16 data);
template void DYNACALL writet<u32>(u32 addr, u32 data);
template void DYNACALL writet<u64>(u32 addr, u64 data);

//ReadMem/WriteMem functions
//ReadMem

u8 DYNACALL read8(u32 Address) { return readt<u8>(Address); }
u16 DYNACALL read16(u32 Address) { return readt<u16>(Address); }
u32 DYNACALL read32(u32 Address) { return readt<u32>(Address); }
u64 DYNACALL read64(u32 Address) { return readt<u64>(Address); }

//WriteMem
void DYNACALL write8(u32 Address,u8 data) { writet<u8>(Address,data); }
void DYNACALL write16(u32 Address,u16 data) { writet<u16>(Address,data); }
void DYNACALL write32(u32 Address,u32 data) { writet<u32>(Address,data); }
void DYNACALL write64(u32 Address,u64 data) { writet<u64>(Address,data); }

#define MEM_ERROR_RETURN_VALUE 0

//default read handler
template<typename T>
static T DYNACALL readMemNotMapped(u32 addresss)
{
	INFO_LOG(MEMORY, "[sh4]read%d from %08x, not mapped (default handler)", (int)sizeof(T), addresss);
	return (T)MEM_ERROR_RETURN_VALUE;
}
//default write hander
template<typename T>
static void DYNACALL writeMemNotMapped(u32 addresss, T data)
{
	INFO_LOG(MEMORY, "[sh4]Write%d to %08x = %x, not mapped (default handler)", (int)sizeof(T), addresss, data);
}

//code to register handlers
//0 is considered error
handler registerHandler(
		ReadMem8FP *read8,
		ReadMem16FP *read16,
		ReadMem32FP *read32,

		WriteMem8FP *write8,
		WriteMem16FP *write16,
		WriteMem32FP *write32)
{
	handler rv = lastRegisteredHandler++;

	assert(rv < HANDLER_COUNT);

	RF8[rv] = read8 == nullptr  ? readMemNotMapped<u8>  : read8;
	RF16[rv] = read16 == nullptr ? readMemNotMapped<u16> : read16;
	RF32[rv] = read32 == nullptr ? readMemNotMapped<u32> : read32;

	WF8[rv] = write8 == nullptr ? writeMemNotMapped<u8> : write8;
	WF16[rv] = write16 == nullptr? writeMemNotMapped<u16> : write16;
	WF32[rv] = write32 == nullptr? writeMemNotMapped<u32> : write32;

	return rv;
}

static u32 FindMask(u32 msk)
{
	u32 s=-1;
	u32 rv=0;

	while(msk!=s>>rv)
		rv++;

	return rv;
}

//map a registered handler to a mem region
void mapHandler(handler Handler, u32 start, u32 end)
{
	assert(start < 0x100);
	assert(end < 0x100);
	assert(start <= end);
	for (u32 i = start; i <= end; i++)
		memInfo_ptr[i] = (u8 *)nullptr + Handler;
}

//map a memory block to a mem region
void mapBlock(void *base, u32 start, u32 end, u32 mask)
{
	assert(start < 0x100);
	assert(end < 0x100);
	assert(start <= end);
	assert((0xFF & (uintptr_t)base) == 0);
	assert(base != nullptr);
	u32 j = 0;
	for (u32 i = start; i <= end; i++)
	{
		memInfo_ptr[i] = &((u8 *)base)[j & mask] + FindMask(mask) - (j & mask);
		j += 0x1000000;
	}
}

void mirrorMapping(u32 new_region, u32 start, u32 size)
{
	u32 end = start + size - 1;
	assert(start < 0x100);
	assert(end < 0x100);
	assert(start <= end);
	assert(!(start >= new_region && end <= new_region));

	u32 j = new_region;
	for (u32 i = start; i <= end; i++)
	{
		memInfo_ptr[j & 0xFF] = memInfo_ptr[i & 0xFF];
		j++;
	}
}

//init/reset/term
void init()
{
	//clear read tables
	memset(RF8, 0, sizeof(RF8));
	memset(RF16, 0, sizeof(RF16));
	memset(RF32, 0, sizeof(RF32));

	//clear write tables
	memset(WF8, 0, sizeof(WF8));
	memset(WF16, 0, sizeof(WF16));
	memset(WF32, 0, sizeof(WF32));

	//clear meminfo table
	memset(memInfo_ptr, 0, sizeof(memInfo_ptr));

	//reset registration index
	lastRegisteredHandler = 0;

	//register default functions (0) for slot 0
	handler defaultHandler = registerHandler(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
	assert(defaultHandler == 0);
	(void)defaultHandler;
}

void term()
{
}

u8* ram_base;
bool fullSpace;
u8 *ramAlias;

#if HOST_CPU == CPU_ARM64 && defined(__linux__) && !defined(__ANDROID__) && FEAT_SHREC == DYNAREC_JIT
#define USE_FULL_SPACE
#endif

// The writable mirror of the AICA RAM is after the guest address space
static u64 aramOffset() {
	return fullSpace ? 4_GB : 512_MB;
}

// After the writable AICA RAM
constexpr u64 RAM_ALIAS = 4_GB + ARAM_SIZE_MAX;

u8 *views;

#ifdef USE_FULL_SPACE
static u8 *viewReservation;
// Textures are locked by the rendering thread
static std::mutex viewMutex;
// Host addresses where each page of RAM, then VRAM, is mapped in the views
static std::vector<u8 *> viewAliases[(RAM_SIZE_MAX + VRAM_SIZE_MAX) / PAGE_SIZE];
static bool viewLocked[std::size(viewAliases)];
static std::vector<u32> viewPages[ViewCount];	// vpn of all known pages

bool initViews()
{
	if (views != nullptr)
		return true;
	if (!fullSpace || sysconf(_SC_PAGESIZE) != 4096 || getenv("FLYCAST_NO_VIEWS") != nullptr)
		return false;
	viewReservation = (u8 *)virtmem::reserve(ViewCount * ViewStride + 64_KB);
	if (viewReservation == nullptr)
		return false;
	u8 *start = (u8 *)(((uintptr_t)viewReservation + 0xffff) & ~(uintptr_t)0xffff);
	views = start + ViewPhysOffset;
	for (u32 i = 0; i < ViewCount; i++)
		virtmem::region_unlock(getView(i) - ViewPhysOffset, ViewPhysOffset);
	return true;
}

// Index in viewAliases, or -1
static int getAliasIndex(u32 paddr)
{
	if ((paddr >> 29) == 7 || (paddr >> 26) == (0x7C000000 >> 26))
		return -1;
	paddr &= 0x1FFFFFFF;
	if ((paddr >> 26) == 3)
		return (paddr & RAM_MASK) / PAGE_SIZE;
	if ((paddr >> 24) == 4 || (paddr >> 24) == 6)
		return ((paddr & VRAM_MASK) + RAM_SIZE_MAX) / PAGE_SIZE;
	return -1;
}

void mapViewPage(u32 view, u32 vaddr, u32 paddr)
{
	const std::lock_guard<std::mutex> _(viewMutex);
	const u32 vpn = vaddr >> 12;
	u32& phys = getViewPhys(view)[vpn];
	if (phys != 0)
		return;
	phys = (paddr & ~0xfff) | 1;
	viewPages[view].push_back(vpn);
	u8 *page = getView(view) + (vaddr & ~0xfff);
	const int index = getAliasIndex(paddr);
	bool rc = true;
	if (index >= 0)
	{
		const u32 offset = index >= (int)(RAM_SIZE_MAX / PAGE_SIZE)
				? MAP_VRAM_START_OFFSET + index * PAGE_SIZE - RAM_SIZE_MAX : MAP_RAM_START_OFFSET + index * PAGE_SIZE;
		rc = virtmem::map_page(page, offset, !viewLocked[index]);
		viewAliases[index].push_back(page);
	}
	else if ((paddr >> 29) != 7 && (paddr & 0x1F800000) == 0x00800000)
		rc = virtmem::map_page(page, MAP_ARAM_START_OFFSET + (paddr & ARAM_MASK & ~0xfff), false);
	if (!rc)
		die("mmap failed");
}

void unmapView(u32 view, u32 vaddr, u64 size)
{
	const std::lock_guard<std::mutex> _(viewMutex);
	const u32 first = vaddr >> 12;
	const u32 last = first + (u32)(size >> 12);
	auto& pages = viewPages[view];
	u32 *phys = getViewPhys(view);
	u8 *base = getView(view);
	bool found = false;
	size_t kept = 0;
	for (u32 vpn : pages)
	{
		if (vpn < first || vpn >= last)
		{
			pages[kept++] = vpn;
			continue;
		}
		found = true;
		const int index = getAliasIndex(phys[vpn]);
		if (index >= 0)
		{
			auto& aliases = viewAliases[index];
			aliases.erase(std::remove(aliases.begin(), aliases.end(), base + ((u64)vpn << 12)), aliases.end());
		}
		phys[vpn] = 0;
	}
	pages.resize(kept);
	if (found)
		virtmem::unmap_pages(base + vaddr, size);
}

static void lockViews(u32 firstPage, u32 offset, u32 size, bool lock)
{
	if (size == 0)
		return;
	const std::lock_guard<std::mutex> _(viewMutex);
	for (u32 i = firstPage + offset / PAGE_SIZE; i <= firstPage + (offset + size - 1) / PAGE_SIZE && i < std::size(viewLocked); i++)
	{
		if (viewLocked[i] == lock)
			continue;
		viewLocked[i] = lock;
		for (u8 *page : viewAliases[i])
			lock ? virtmem::region_lock(page, PAGE_SIZE) : virtmem::region_unlock(page, PAGE_SIZE);
	}
}

bool getViewAddress(const void *p, u32& view, u32& vaddr)
{
	if (views == nullptr || (const u8 *)p < views)
		return false;
	const u64 offset = (const u8 *)p - views;
	if (offset / ViewStride >= ViewCount || offset % ViewStride >= 4_GB)
		return false;
	view = (u32)(offset / ViewStride);
	vaddr = (u32)(offset % ViewStride);
	return true;
}

void *translateViewPointer(void *p)
{
	u32 view, vaddr;
	if (!getViewAddress(p, view, vaddr))
		return p;
	const u32 phys = getViewPhys(view)[vaddr >> 12];
	const int index = phys == 0 ? -1 : getAliasIndex(phys);
	if (index < 0)
		return p;
	if (index >= (int)(RAM_SIZE_MAX / PAGE_SIZE))
		return ram_base + 0x04000000 + index * PAGE_SIZE - RAM_SIZE_MAX + (vaddr & 0xfff);
	else
		return ram_base + 0x0C000000 + index * PAGE_SIZE + (vaddr & 0xfff);
}

static void resetViews()
{
	if (views != nullptr)
		for (u32 i = 0; i < ViewCount; i++)
			unmapView(i, 0, 4_GB);
	memset(viewLocked, 0, sizeof(viewLocked));
}

static void termViews()
{
	resetViews();
	if (views != nullptr)
		virtmem::release(viewReservation, ViewCount * ViewStride + 64_KB);
	views = nullptr;
}
#else
bool initViews() { return false; }
void mapViewPage(u32 view, u32 vaddr, u32 paddr) {}
void unmapView(u32 view, u32 vaddr, u64 size) {}
static void lockViews(u32 firstPage, u32 offset, u32 size, bool lock) {}
bool getViewAddress(const void *p, u32& view, u32& vaddr) { return false; }
void *translateViewPointer(void *p) { return p; }
static void resetViews() {}
static void termViews() {}
#endif

// Protects or unprotects a range in all the mirrors that are write protected.
// offset is in the first 512 MB
static void lockMirrors(u32 offset, u32 size, bool lock, bool p1)
{
	auto change = lock ? virtmem::region_lock : virtmem::region_unlock;
	change(ram_base + offset, size);
	if (fullSpace)
	{
		if (p1)
			change(ram_base + 0x80000000u + offset, size);
		change(ram_base + 0xA0000000u + offset, size);
	}
}

void lockRam(u32 offset, u32 size) {
	lockViews(0, offset & RAM_MASK, size, true);
	lockMirrors(offset, size, true, true);
}

void unlockRam(u32 offset, u32 size) {
	lockViews(0, offset & RAM_MASK, size, false);
	lockMirrors(offset, size, false, true);
}

// Returns the address in the first 512 MB for a pointer in one of the mapped regions, or -1
u32 getRegionOffset(void *p)
{
	const uintptr_t offset = (uintptr_t)p - (uintptr_t)ram_base;
	if (offset < 0x20000000)
		return (u32)offset;
	if (fullSpace && offset >= 0x80000000u && offset < 0xC0000000u)
		return (u32)offset & 0x1FFFFFFF;
	return -1;
}

static void *malloc_pages(size_t size)
{
	return allocAligned(PAGE_SIZE, size);
}

static void free_pages(void *p)
{
	freeAligned(p);
}

#if FEAT_SHREC != DYNAREC_NONE

// Resets the FPCB table (by either clearing it to the default val
// or by flushing it and making it fault on access again.
void bm_reset()
{
	// If we allocated it via vmem:
	if (ram_base)
		virtmem::reset_mem(p_sh4rcb->fpcb, sizeof(p_sh4rcb->fpcb));
	else
		// We allocated it via a regular malloc/new/whatever on the heap
		bm_vmem_pagefill((void**)p_sh4rcb->fpcb, sizeof(p_sh4rcb->fpcb));
}

// This gets called whenever there is a pagefault, it is possible that it lands
// on the fpcb memory range, which is allocated on miss. Returning true tells the
// fault handler this was us, and that the page is resolved and can continue the execution.
bool bm_lockedWrite(u8* address)
{
	if (!ram_base)
		return false;  // No vmem, therefore not us who caused this.

	uintptr_t ptrint = (uintptr_t)address;
	uintptr_t start  = (uintptr_t)p_sh4rcb->fpcb;
	uintptr_t end    = start + sizeof(p_sh4rcb->fpcb);

	if (ptrint >= start && ptrint < end)
	{
		// Alloc the page then and initialize it to default values
		void *aligned_addr = (void*)(ptrint & (~PAGE_MASK));
		virtmem::ondemand_page(aligned_addr, PAGE_SIZE);
		bm_vmem_pagefill((void**)aligned_addr, PAGE_SIZE);
		return true;
	}
	return false;
}
#endif

bool reserve()
{
	if (ram_base != nullptr)
		return true;

	constexpr size_t memSize = RAM_SIZE_MAX + VRAM_SIZE_MAX + ARAM_SIZE_MAX + elan::ERAM_SIZE_MAX;
	fullSpace = false;
#ifdef USE_FULL_SPACE
	if (getenv("FLYCAST_SMALL_VMEM") == nullptr && virtmem::init((void**)&ram_base, (void**)&p_sh4rcb, memSize, 4_GB + RAM_SIZE_MAX))
	{
		fullSpace = true;
		return true;
	}
#endif
	virtmem::init((void**)&ram_base, (void**)&p_sh4rcb, memSize);
	return true;
}

static void termMappings()
{
	if (ram_base == nullptr)
	{
		free_pages(p_sh4rcb);
		p_sh4rcb = nullptr;
		mem_b.free();
		vram.free();
		aica::aica_ram.free();
		free_pages(elan::RAM);
		elan::RAM = nullptr;
		// Don't leave the address map pointing at freed memory. A null entry
		// routes accesses to handler 0 (not mapped), which touches nothing.
		memset(memInfo_ptr, 0, sizeof(memInfo_ptr));
	}
}

void initMappings()
{
	resetViews();
	termMappings();
	// Fallback to statically allocated buffers, this results in slow-ops being generated.
	if (ram_base == nullptr)
	{
		WARN_LOG(VMEM, "Warning! nvmem is DISABLED (due to failure or not being built-in)");

		// Allocate it all and initialize it.
		p_sh4rcb = (Sh4RCB*)malloc_pages(sizeof(Sh4RCB));
#if FEAT_SHREC != DYNAREC_NONE
		bm_vmem_pagefill((void**)p_sh4rcb->fpcb, sizeof(p_sh4rcb->fpcb));
#endif
		memset(&p_sh4rcb->cntx, 0, sizeof(p_sh4rcb->cntx));

		mem_b.alloc(RAM_SIZE);
		vram.alloc(VRAM_SIZE);
		aica::aica_ram.alloc(ARAM_SIZE);
		elan::RAM = (u8*)malloc_pages(elan::ERAM_SIZE);
	}
	else {
		NOTICE_LOG(VMEM, "Info: nvmem is enabled");
		INFO_LOG(VMEM, "Info: p_sh4rcb: %p ram_base: %p", p_sh4rcb, ram_base);
		// Map the different parts of the memory file into the new memory range we got.
		const virtmem::Mapping mem_mappings[] = {
			{0x00000000, 0x00800000,                               0,         0, false},  // Area 0 -> unused
			{0x00800000, 0x01000000,           MAP_ARAM_START_OFFSET, ARAM_SIZE, false},  // Aica
			{0x01000000, 0x04000000,                               0,         0, false},  // More unused
			{0x04000000, 0x05000000,           MAP_VRAM_START_OFFSET, VRAM_SIZE,  true},  // Area 1 (vram, 16MB, wrapped on DC as 2x8MB)
			{0x05000000, 0x06000000,                               0,         0, false},  // 32 bit path (unused)
			{0x06000000, 0x07000000,           MAP_VRAM_START_OFFSET, VRAM_SIZE,  true},  // VRAM mirror
			{0x07000000, 0x08000000,                               0,         0, false},  // 32 bit path (unused) mirror
			{0x08000000, 0x0A000000,                               0,         0, false},  // Area 2
			{0x0A000000, 0x0C000000,           MAP_ERAM_START_OFFSET, elan::ERAM_SIZE, true},  // Area 2 (Elan RAM)
			{0x0C000000, 0x10000000,            MAP_RAM_START_OFFSET,  RAM_SIZE,  true},  // Area 3 (main RAM + 3 mirrors)
			{0x10000000, 0x20000000,                               0,         0, false},  // Area 4-7 (unused)
			// This is outside of the 512MB addr space. We map 8MB in all cases to help some games read past the end of aica ram
			{aramOffset(), aramOffset() + 0x800000, MAP_ARAM_START_OFFSET, ARAM_SIZE,  true},  // writable aica ram
		};
		virtmem::create_mappings(&mem_mappings[0], std::size(mem_mappings));
		if (fullSpace)
		{
			// VRAM isn't mapped in P1: it's never cached by games, and each mirror makes texture locks slower
			const virtmem::Mapping mirrors[] = {
				{0x8C000000, 0x90000000,        MAP_RAM_START_OFFSET,  RAM_SIZE,  true},
				{0xA0800000, 0xA1000000,       MAP_ARAM_START_OFFSET, ARAM_SIZE, false},
				{0xA4000000, 0xA5000000,       MAP_VRAM_START_OFFSET, VRAM_SIZE,  true},
				{0xA6000000, 0xA7000000,       MAP_VRAM_START_OFFSET, VRAM_SIZE,  true},
				{0xAC000000, 0xB0000000,        MAP_RAM_START_OFFSET,  RAM_SIZE,  true},
				{RAM_ALIAS, RAM_ALIAS + RAM_SIZE, MAP_RAM_START_OFFSET, RAM_SIZE,  true},
			};
			virtmem::create_mappings(&mirrors[0], std::size(mirrors));
			ramAlias = ram_base + RAM_ALIAS;
		}

		// Point buffers to actual data pointers
		// This *must* be the first r/w mirror (switch)
		aica::aica_ram.setRegion(&ram_base[aramOffset()], ARAM_SIZE); // Points to the writable AICA addrspace
		vram.setRegion(&ram_base[0x04000000], VRAM_SIZE); // Points to first vram mirror (writable and lockable)
		mem_b.setRegion(&ram_base[0x0C000000], RAM_SIZE); // Main memory, first mirror
		elan::RAM = &ram_base[0x0A000000];
	}

	// Clear out memory
	aica::aica_ram.zero();
	vram.zero();
	mem_b.zero();
	NOTICE_LOG(VMEM, "BASE %p RAM(%d MB) %p VRAM64(%d MB) %p ARAM(%d MB) %p",
			ram_base,
			(u32)(RAM_SIZE / 1_MB), &mem_b[0],
			(u32)(VRAM_SIZE / 1_MB), &vram[0],
			(u32)(ARAM_SIZE / 1_MB), &aica::aica_ram[0]);
}

void release()
{
	if (ram_base != nullptr)
	{
		termViews();
		virtmem::destroy();
		ram_base = nullptr;
		ramAlias = nullptr;
	}
	else
	{
		unprotectVram(0, VRAM_SIZE);
		termMappings();
	}
}

void protectVram(u32 addr, u32 size)
{
	addr &= VRAM_MASK;
#ifndef __SWITCH__
	if (virtmemEnabled())
	{
		lockViews(RAM_SIZE_MAX / PAGE_SIZE, addr, size, true);
		lockMirrors(0x04000000 + addr, size, true, false);	// P0
		//virtmem::region_lock(ram_base + 0x06000000 + addr, size);	// P0 - mirror
		if (VRAM_SIZE == 0x800000)
		{
			// wraps when only 8MB VRAM
			lockMirrors(0x04000000 + addr + VRAM_SIZE, size, true, false);	// P0 wrap
			//virtmem::region_lock(ram_base + 0x06000000 + addr + VRAM_SIZE, size);	// P0 mirror wrap
		}
	}
	else
#endif
	{
		virtmem::region_lock(&vram[addr], size);
	}
}

void unprotectVram(u32 addr, u32 size)
{
	addr &= VRAM_MASK;
#ifndef __SWITCH__
	if (virtmemEnabled())
	{
		lockViews(RAM_SIZE_MAX / PAGE_SIZE, addr, size, false);
		lockMirrors(0x04000000 + addr, size, false, false);		// P0
		//virtmem::region_unlock(ram_base + 0x06000000 + addr, size);	// P0 - mirror
		if (VRAM_SIZE == 0x800000)
		{
			// wraps when only 8MB VRAM
			lockMirrors(0x04000000 + addr + VRAM_SIZE, size, false, false);		// P0 wrap
			//virtmem::region_unlock(ram_base + 0x06000000 + addr + VRAM_SIZE, size);	// P0 mirror wrap
		}
	}
	else
#endif
	{
		virtmem::region_unlock(&vram[addr], size);
	}
}

u32 getVramOffset(void *addr)
{
#ifndef __SWITCH__
	if (virtmemEnabled())
	{
		// P1 isn't mapped
		if ((((uintptr_t)addr - (uintptr_t)ram_base) >> 29) == 4)
			return -1;
		const u32 offset = getRegionOffset(addr);
		if (offset == (u32)-1 || (offset >> 24) != 4)
			return -1;

		return offset & VRAM_MASK;
	}
	else
#endif
	{
		uintptr_t offset = virtmem::untag(addr) - virtmem::untag(&vram[0]);
		if (offset >= VRAM_SIZE)
			return -1;

		return (u32)offset;
	}
}

void getAddress(void** out_ram_base, void** out_ram, void** out_vram, void** out_aica) {
    if (ram_base != nullptr) {
        *out_ram_base =	ram_base;
        *out_ram = &mem_b[0];
        *out_vram = &vram[0];
        *out_aica = &aica::aica_ram[0];
    } else {
        *out_ram_base =	nullptr;
        *out_ram = nullptr;
        *out_vram = nullptr;
        *out_aica = nullptr;
    }
}

} // namespace addrspace
