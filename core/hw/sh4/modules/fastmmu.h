/*
	Used by the arm64 recompiler when the mmu is on (Windows CE games). Each address space (ASID) has a view of the guest
	virtual memory, see addrspace.h, and a table of blocks by virtual address.
*/
#pragma once
#include "types.h"
#include "hw/mem/addrspace.h"

struct MmuFastTables
{
	static constexpr u32 JumpCount = 1 << 14;
	struct Jump
	{
		u64 vaddr;
		void *code;		// executable address
	};
	static_assert(JumpCount * sizeof(Jump) == addrspace::ViewJumpOffset);

	// Physical address | 1 of each 4K page of the store queue area
	u32 sq[0x4000];

	static u32 jumpIndex(u32 vaddr) {
		// Libraries are aligned, so many blocks have the same lower bits
		return ((vaddr ^ (vaddr >> 12)) >> 1) % JumpCount;
	}
};

extern MmuFastTables mmuFast;

static inline bool mmuFastAvailable() {
	return addrspace::views != nullptr;
}
// The current view is stored just before the sh4 context
static constexpr int MmuViewOffset = -8;

void mmuFastInit();
// Forget all user pages
void mmuFastFlush();
// Forget the pages of slot 0, that depend on the ASID, and all jumps
void mmuFastTlbChanged();
void mmuFastFlushJumps();
// The ASID has changed
void mmuFastSwitchAsid();
void mmuFastAddJump(u32 vaddr, void *code);
// Code at a virtual address if it's known in the current address space, or null
void *mmuFastFindJump(u32 vaddr);
// Remove a single block
void mmuFastRemoveJump(u32 vaddr, void *code);
void mmuFastAddPage(u32 vaddr, u32 paddr);
void mmuFastAddSq(u32 vaddr, u32 paddr);
