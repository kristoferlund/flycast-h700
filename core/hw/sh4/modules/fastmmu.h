/*
	Tables used by the arm64 recompiler when the mmu is on (Windows CE games) and the whole guest address space is mapped.
*/
#pragma once
#include "types.h"

struct MmuFastTables
{
	static constexpr u32 JumpCount = 1 << 14;

	// Windows CE switches between a few processes many times per frame: each one keeps its jumps.
	static constexpr u32 JumpTables = 8;

	struct Jump
	{
		u64 vaddr;
		void *code;		// executable address
	};
	// Table of the current ASID. Generated code reads it just before page.
	Jump *currentJumps;
	// Host address of each virtual 4K page, minus its virtual address. 0 if unknown.
	u64 page[0x100000];
	// Blocks by virtual address. The entries are valid until the next change of the TLB.
	Jump jump[JumpTables][JumpCount];
	// Physical address | 1 of each 4K page of the store queue area
	u32 sq[0x4000];

	static u32 jumpIndex(u32 vaddr) {
		// Libraries are aligned, so many blocks have the same lower bits
		return ((vaddr ^ (vaddr >> 12)) >> 1) % JumpCount;
	}
};

extern MmuFastTables mmuFast;

void mmuFastInit();
// Same scope as mmuAddressLUTFlush()
void mmuFastFlush(bool full);
void mmuFastFlushJumps();
// The ASID has changed
void mmuFastSwitchAsid();
void mmuFastAddJump(u32 vaddr, void *code);
// Remove a single block
void mmuFastRemoveJump(u32 vaddr, void *code);
void mmuFastAddPage(u32 vaddr, u32 paddr);
void mmuFastAddSq(u32 vaddr, u32 paddr);
