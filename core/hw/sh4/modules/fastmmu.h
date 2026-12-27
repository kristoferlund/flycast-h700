/*
	Tables used by the arm64 recompiler when the mmu is on (Windows CE games) and the whole guest address space is mapped.
*/
#pragma once
#include "types.h"

struct MmuFastTables
{
	static constexpr u32 JumpCount = 4096;

	// Host address of each virtual 4K page, minus its virtual address. 0 if unknown.
	u64 page[0x100000];
	// Blocks by virtual address. An entry is only valid until the next change of the address space.
	struct Jump
	{
		u64 vaddr;
		void *code;		// executable address
	} jump[JumpCount];
	// Physical address | 1 of each 4K page of the store queue area
	u32 sq[0x4000];

	static u32 jumpIndex(u32 vaddr) {
		return (vaddr >> 1) % JumpCount;
	}
};

extern MmuFastTables mmuFast;

void mmuFastInit();
// Same scope as mmuAddressLUTFlush()
void mmuFastFlush(bool full);
void mmuFastFlushJumps();
void mmuFastAddJump(u32 vaddr, void *code);
// Remove a single block
void mmuFastRemoveJump(u32 vaddr, void *code);
void mmuFastAddPage(u32 vaddr, u32 paddr);
void mmuFastAddSq(u32 vaddr, u32 paddr);
