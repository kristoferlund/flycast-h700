/*
	Idle loop skipping with exact timing.

	Games wait for the next vblank, DMA, etc. in loops that read a few variables in main RAM. Main RAM only
	changes when the SH4 writes to it or in a scheduler callback, and callbacks are only called at the end of a
	time slice when sh4_sched_next expires. So if one turn of such a loop leaves the SH4 context as it was, all the
	following turns do the same thing until the next event.

	At the end of a time slice we run one turn of the loop on a copy of the context, with a small interpreter that
	only knows operations without side effects. If the context is the same after that turn, we compute at which block
	of which turn the next event is due, set the context as it is on entry of that block, and set the cycle counter
	and sh4_sched_next to the values the generated code would have reached. The event is then handled the normal way.
*/
#include "types.h"

#if FEAT_SHREC != DYNAREC_NONE
#include "idle.h"
#include "blockmanager.h"
#include "ngen.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_interpreter.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/modules/mmu.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>

namespace
{

// Compact and without branches to select the operands: this runs a lot, with cold caches
struct Operand
{
	u8 imm;		// 0: index of a 32-bit word in Sh4Context, 1: index in the immediate values of the block
	u8 index;
};

struct IdleOp
{
	u8 op;
	u8 size;
	u8 rd;
	bool addImm;	// jdyn with an offset
	Operand rs1, rs2, rs3;
};

constexpr size_t MaxBlockOps = 24;

struct IdleCode
{
	u32 count;
	u32 immCount;
	u32 imms[MaxBlockOps * 3 + 1];	// the first one is 0
	IdleOp ops[MaxBlockOps];
};
static_assert(sizeof(Sh4Context) / 4 <= 256);
static_assert(shop_max <= 256);

// One cache line
struct alignas(64) IdleBlock
{
	u32 pc = 1;		// impossible value
	u32 generation = 0;
	bool pure = false;
	bool hasJcond;
	u16 skipCount = 0;
	u16 failures = 0;
	u16 cycles;
	BlockEndType type;
	u32 branch;
	u32 next;
	u32 opCount;
	// Immediate values followed by the instructions
	std::unique_ptr<u32[]> code;

	const u32 *imms() const { return code.get(); }
	const IdleOp *ops() const { return (const IdleOp *)&code[immCount]; }
	u32 immCount;
};

constexpr u32 CacheSize = 4096;
constexpr int MaxLoopBlocks = 24;

IdleBlock cache[CacheSize];

// Where the last time slices ended. A guest that waits is found at the same few places again and again,
// so this keeps the cost close to nothing when it is busy.
// Bit 0 is set if the block isn't part of an idle loop.
alignas(64) u32 recentPcs[32];

inline u32& recentPc(u32 pc) {
	return recentPcs[((pc >> 1) ^ (pc >> 6)) % std::size(recentPcs)];
}

// Changes when blocks are discarded
u32 generation = 1;

bool convert(const shil_param& prm, IdleCode& code, Operand& out)
{
	if (prm.is_null()) {
		out = { 1, 0 };
		return true;
	}
	if (prm.is_imm()) {
		out = { 1, (u8)code.immCount };
		code.imms[code.immCount++] = prm._imm;
		return true;
	}
	if (!prm.is_r32())
		return false;
	out = { 0, (u8)(prm.reg_offset() / 4) };
	return true;
}

bool isPure(const RuntimeBlockInfo& block, IdleCode& code)
{
	code.count = 0;
	code.immCount = 1;
	code.imms[0] = 0;
	// Blocks that check their own code are left alone
	if ((!block.read_only && !block.tracked) || block.temp_block || block.guest_cycles == 0 || block.guest_cycles > SH4_TIMESLICE
			|| block.oplist.size() > MaxBlockOps)
		return false;
	switch (block.BlockType)
	{
	case BET_StaticJump:
	case BET_StaticCall:
	case BET_Cond_0:
	case BET_Cond_1:
	case BET_DynamicJump:
	case BET_DynamicCall:
	case BET_DynamicRet:
		break;
	default:
		return false;
	}
	for (const shil_opcode& op : block.oplist)
	{
		switch (op.op)
		{
		case shop_mov32:
		case shop_jdyn:
		case shop_jcond:
		case shop_and:
		case shop_or:
		case shop_xor:
		case shop_not:
		case shop_neg:
		case shop_add:
		case shop_sub:
		case shop_shl:
		case shop_shr:
		case shop_sar:
		case shop_ext_s8:
		case shop_ext_s16:
		case shop_test:
		case shop_seteq:
		case shop_setge:
		case shop_setgt:
		case shop_setae:
		case shop_setab:
			break;
		case shop_readm:
		case shop_writem:
			if (op.size != 1 && op.size != 2 && op.size != 4)
				return false;
			break;
		default:
			return false;
		}
		IdleOp& iop = code.ops[code.count++];
		iop = {};
		iop.op = (u8)op.op;
		iop.size = (u8)op.size;
		iop.addImm = op.rs2.is_imm();
		if (!convert(op.rs1, code, iop.rs1) || !convert(op.rs2, code, iop.rs2) || !convert(op.rs3, code, iop.rs3))
			return false;
		if (op.op != shop_writem)
		{
			if (!op.rd.is_r32() || !op.rd2.is_null())
				return false;
			iop.rd = (u8)(op.rd.reg_offset() / 4);
		}
	}
	return true;
}

IdleBlock *getBlock(u32 pc)
{
	IdleBlock& entry = cache[((pc >> 1) ^ (pc >> 13)) % CacheSize];
	if (entry.pc != pc || entry.generation != generation)
	{
		void *hostCode = (void *)bm_GetCodeByVAddr(pc);
		if (hostCode == (void *)ngen_FailedToFindBlock)
			return nullptr;
		RuntimeBlockInfoPtr block = bm_GetBlock(hostCode);
		if (block == nullptr)
			return nullptr;
		entry.pc = pc;
		entry.generation = generation;
		entry.failures = 0;
		entry.skipCount = 0;
		entry.type = block->BlockType;
		entry.hasJcond = block->has_jcond;
		entry.cycles = block->guest_cycles;
		entry.branch = block->BranchBlock;
		entry.next = block->NextBlock;
		IdleCode code;
		entry.pure = isPure(*block, code);
		if (entry.pure)
		{
			entry.immCount = code.immCount;
			entry.opCount = code.count;
			entry.code = std::make_unique<u32[]>(code.immCount + (code.count * sizeof(IdleOp) + 3) / 4);
			memcpy(&entry.code[0], code.imms, code.immCount * 4);
			memcpy(&entry.code[code.immCount], code.ops, code.count * sizeof(IdleOp));
		}
	}
	return entry.pure ? &entry : nullptr;
}

inline bool isPlainRam(u32 addr, u32 size) {
	return IsOnRam(addr) && (addr & (size - 1)) == 0;
}

// Runs a block. Returns false if it can't be done without side effects.
bool runBlock(const IdleBlock& block, Sh4Context& ctx, u32& nextPc)
{
	u32 * const regs = (u32 *)&ctx;
	const u32 * const sources[] = { regs, block.imms() };
	auto get = [&sources](Operand o) { return sources[o.imm][o.index]; };
	const IdleOp *end = block.ops() + block.opCount;
	for (const IdleOp *pop = block.ops(); pop != end; pop++)
	{
		const IdleOp& op = *pop;
		const u32 a = get(op.rs1);
		const u32 b = get(op.rs2);
		u32 r;
		switch (op.op)
		{
		case shop_mov32: r = a; break;
		case shop_jcond:
		case shop_jdyn: r = op.addImm ? a + b : a; break;
		case shop_and: r = a & b; break;
		case shop_or: r = a | b; break;
		case shop_xor: r = a ^ b; break;
		case shop_not: r = ~a; break;
		case shop_neg: r = 0 - a; break;
		case shop_add: r = a + b; break;
		case shop_sub: r = a - b; break;
		case shop_shl: r = a << (b & 31); break;
		case shop_shr: r = a >> (b & 31); break;
		case shop_sar: r = (u32)((s32)a >> (b & 31)); break;
		case shop_ext_s8: r = (u32)(s32)(s8)a; break;
		case shop_ext_s16: r = (u32)(s32)(s16)a; break;
		case shop_test: r = (a & b) == 0; break;
		case shop_seteq: r = a == b; break;
		case shop_setge: r = (s32)a >= (s32)b; break;
		case shop_setgt: r = (s32)a > (s32)b; break;
		case shop_setae: r = a >= b; break;
		case shop_setab: r = a > b; break;
		case shop_readm:
		case shop_writem:
			{
				const u32 addr = a + get(op.rs3);
				if (!isPlainRam(addr, op.size))
					return false;
				const void *p = &mem_b[addr & RAM_MASK];
				if (op.op == shop_writem)
				{
					// Writing the value that is already there changes nothing, unless there's code in that page
					if (bm_IsCodePage(addr) || memcmp(p, &b, op.size) != 0)
						return false;
					continue;
				}
				if (op.size == 1)
					r = (u32)(s32)*(const s8 *)p;
				else if (op.size == 2)
					r = (u32)(s32)*(const s16 *)p;
				else
					r = *(const u32 *)p;
			}
			break;
		default:
			return false;
		}
		regs[op.rd] = r;
	}
	switch (block.type)
	{
	case BET_StaticJump:
	case BET_StaticCall:
		nextPc = block.branch;
		break;
	case BET_Cond_0:
	case BET_Cond_1:
		{
			const u32 cond = block.hasJcond ? ctx.jdyn : ctx.sr.T;
			nextPc = (cond != 0) == (block.type == BET_Cond_1) ? block.branch : block.next;
		}
		break;
	default:
		nextPc = ctx.jdyn;
		break;
	}
	return true;
}

bool skipLoop(IdleBlock& first)
{
	Sh4Context& ctx = Sh4cntx;
	// Cycles left until the time slice that triggers the next event ends
	const int slices = ctx.sh4_sched_next / SH4_TIMESLICE;
	const int budget = ctx.cycle_counter + slices * SH4_TIMESLICE;

	Sh4Context copy = ctx;
	const IdleBlock *blocks[MaxLoopBlocks];
	u32 pcs[MaxLoopBlocks];
	const u32 startPc = first.pc;
	int count = 0;
	int loopCycles = 0;
	u32 pc = startPc;
	do {
		const IdleBlock *block = count == 0 ? &first : count < MaxLoopBlocks ? getBlock(pc) : nullptr;
		if (block == nullptr)
			return false;
		pcs[count] = pc;
		blocks[count++] = block;
		loopCycles += block->cycles;
		if (loopCycles > budget || !runBlock(*block, copy, pc))
			return false;
	} while (pc != startPc);
	// Two blocks of the loop may use the same cache entry, and then only the last one is still there
	for (int i = 0; i < count; i++)
		if (blocks[i]->pc != pcs[i])
			return false;

	// Not a guest register: only valid inside a block, and the generated code may not even store it
	copy.jdyn = ctx.jdyn;
	if (memcmp(&copy, &ctx, sizeof(ctx)) != 0)
		return false;

	// Whole turns, then the blocks that start before the slice ends
	int left = budget % loopCycles;
	// The path is the one just taken, unless the frontend changes the RAM meanwhile (cheats). Then stop early.
	for (int i = 0; left >= 0 && i < count && pcs[i] == pc; i++)
	{
		left -= blocks[i]->cycles;
		runBlock(*blocks[i], ctx, pc);
	}
	const int slicesLeft = std::max(left, 0) / SH4_TIMESLICE;
	ctx.pc = pc;
	ctx.cycle_counter = left - slicesLeft * SH4_TIMESLICE;
	ctx.sh4_sched_next -= (slices - slicesLeft) * SH4_TIMESLICE;
	return true;
}

}

int DYNACALL idle_updateSystem()
{
	if (UpdateSystem_INTC())
		return 1;
	Sh4Context& ctx = Sh4cntx;
	if (ctx.sh4_sched_next < SH4_TIMESLICE || ctx.cycle_counter < 0 || ctx.interrupt_pend != 0 || !ctx.CpuRunning)
		return 0;
	u32& recent = recentPc(ctx.pc);
	if (recent != ctx.pc)
	{
		if (recent != (ctx.pc | 1))
			recent = ctx.pc;
		return 0;
	}
	IdleBlock *block = getBlock(ctx.pc);
	if (block == nullptr) {
		recent |= 1;
		return 0;
	}
	if (block->skipCount != 0) {
		block->skipCount--;
		return 0;
	}
	if (skipLoop(*block)) {
		block->failures = 0;
		return 1;
	}
	// Don't waste time on blocks that aren't part of an idle loop
	if (block->failures < 1000)
		block->failures++;
	if (block->failures > 4)
		block->skipCount = block->failures;
	return 0;
}

void idle_reset()
{
	generation++;
	// The new blocks may be different
	for (u32& pc : recentPcs)
		pc = 0;
}
#endif
