/*
	Copyright 2019 flyinghead

	This file is part of reicast.

    reicast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    reicast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with reicast.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "types.h"

#if FEAT_SHREC == DYNAREC_JIT && HOST_CPU == CPU_ARM64

#ifndef _M_ARM64
#include <unistd.h>
#endif
#include <deque>
#include <map>

#include <aarch64/macro-assembler-aarch64.h>
using namespace vixl::aarch64;

//#define NO_BLOCK_LINKING

#include "hw/sh4/sh4_opcode_list.h"

#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_interrupts.h"
#include "arm64_unwind.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/dyna/ngen.h"
#include "hw/sh4/dyna/idle.h"
#include "hw/sh4/modules/fastmmu.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/sh4/sh4_rom.h"
#include "arm64_regalloc.h"
#include "arm64_sched.h"
#include "hw/mem/addrspace.h"
#include "oslib/virtmem.h"
#include "emulator.h"

static void jitWriteProtect(Sh4CodeBuffer &codeBuffer, bool enable);

struct DynaRBI : RuntimeBlockInfo
{
	DynaRBI(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer)
	: sh4ctx(sh4ctx), codeBuffer(codeBuffer) {}
	u32 Relink() override;

	// Host register holding the branch condition (0 or 1) at the end of the block, or -1
	int condReg = -1;
	// Compiled with the mmu and a full address space
	// Accesses to the guest memory, in case the page isn't known yet
	struct MemAccess
	{
		u32 offset;			// of the host instruction
		u32 pc;
		u16 firstUnsaved;
		u8 unsavedCount;
		bool write;
	};
	std::vector<MemAccess> accesses;
	std::vector<std::pair<u8, u8>> unsaved;		// sh4 register, host register
	bool fastMmu = false;
	// Exits made of a single instruction, that can only be linked directly
	bool shortBranch = false;
	bool shortNext = false;
	// Offset of the code that checks the block if it's tracked. The first instruction is replaced by a branch
	// to this offset when the block must be checked
	u32 checkOffset = 0;

	void EnableCheck() override
	{
		if (checkOffset == 0)
			return;
		jitWriteProtect(codeBuffer, false);
		u32 *start = (u32 *)code;
		*start = 0x14000000 | (checkOffset / 4);	// b
		virtmem::flush_cache(CC_RW2RX(start), CC_RW2RX(start + 1), start, start + 1);
		jitWriteProtect(codeBuffer, true);
	}

private:
	Sh4Context& sh4ctx;
	Sh4CodeBuffer& codeBuffer;
};

static u64 jmp_stack;
static Arm64UnwindInfo unwinder;

static void (*mainloop)(void *context);
static void (*handleException)();

struct DynaCode;

static DynaCode *arm64_intc_sched;
static DynaCode *arm64_no_update;
static DynaCode *blockCheckFail;
static DynaCode *checkBlockAddr;
static DynaCode *checkBlockFpu;
static DynaCode *linkBlockGenericStub;
static DynaCode *linkBlockBranchStub;
static DynaCode *linkBlockNextStub;
static DynaCode *exitBlockBranchStub;
static DynaCode *exitBlockNextStub;
static DynaCode *mmuJumpStub;
static DynaCode *mmuUnknownStub;
static DynaCode *mmuFaultStub;
static u64 mmuFaultPc;		// host pc of the access to an unknown page
static u64 mmuFaultAddress;	// guest address
static DynaCode *writeStoreQueue32;
static DynaCode *writeStoreQueue64;

// Out-of-line handlers for the memory accesses that can't use the fast path.
// They take the address in w0 and move the value from/to the allocated registers.
static constexpr int STUB_GREGS = 8;	// w19-w26
static constexpr int STUB_FREGS = 8;	// s8-s15
static constexpr int FIRST_GREG = 19;
static constexpr int FIRST_FREG = 8;
static DynaCode *readStub[3][STUB_GREGS];		// size 1, 2, 4
static DynaCode *readStubF[STUB_FREGS];
static DynaCode *readStub64[STUB_FREGS][STUB_FREGS];
static DynaCode *writeStub[3][STUB_GREGS];
static DynaCode *writeStubF[STUB_FREGS];
static DynaCode *writeStub64[STUB_FREGS][STUB_FREGS];
static DynaCode *sqStub[STUB_GREGS];
// With a full address space, an access is a single instruction and it's replaced by a call to one of these.
// They take the address in any register: w0 or w19-w26.
enum DirectAccess { DA_Read8, DA_Read16, DA_Read32, DA_ReadF, DA_Write8, DA_Write16, DA_Write32, DA_WriteF, DA_Sq, DA_SqF, DA_Count,
	DA_Read64 = DA_Count, DA_Write64, DA_MmuCount };	// the last two only with the mmu
static DynaCode *trackedStub[3][STUB_GREGS + 1][STUB_GREGS + 1];	// size 1, 2, 4. The value can also be in w1
static DynaCode *trackedStubF[STUB_GREGS + 1][STUB_FREGS];
static DynaCode *directStub[DA_Count][STUB_GREGS + 1][STUB_GREGS];
// Same with the mmu. The address is in w0, w5-w7 or w19-w26, the value can also be in w2.
static constexpr int MMU_ADDRS = 4 + STUB_GREGS;
static DynaCode *mmuStub[DA_MmuCount][MMU_ADDRS][STUB_GREGS + 1];
static DynaCode *sqStubF[STUB_FREGS];
static DynaCode *sqStub64[STUB_FREGS][STUB_FREGS];
// Same with the mmu. The virtual address is in w12
static DynaCode *mmuReadStub64[STUB_FREGS][STUB_FREGS];
static DynaCode *mmuWriteStub64[STUB_FREGS][STUB_FREGS];

// Additional stack slots after the saved registers
static constexpr int FRAME_SIZE = 272;
static constexpr int FRAME_LR = 160;
static constexpr int FRAME_FPCB = 168;
static constexpr int FRAME_CONTEXT = 176;
static constexpr int FRAME_SCRATCH = 192;	// 9 registers

// With the mmu and if fast accesses are available, x27 is the view of the current address space. See addrspace.h
static inline bool fastMmu() {
	return mmu_enabled() && mmuFastAvailable();
}

// Holds Sh4Context::cycle_counter. The value in the context is updated before calling
// a function and read back after, since it may use it (timers) or change it (Sh4Interpreter::Stop() when a register
// write ends the frame).
#define CYCLES_REG w26

static void jitWriteProtect(Sh4CodeBuffer &codeBuffer, bool enable)
{
#ifdef TARGET_IPHONE
    if (enable)
    	virtmem::region_set_exec(codeBuffer.getBase(), codeBuffer.getSize());
    else
    	virtmem::region_unlock(codeBuffer.getBase(), codeBuffer.getSize());
#else
    JITWriteProtect(enable);
#endif
}

static void interpreter_fallback(Sh4Context *ctx, u16 op, OpCallFP *oph, u32 pc)
{
	try {
		oph(ctx, op);
	} catch (SH4ThrownException& ex) {
		if (pc & 1)
		{
			// Delay slot
			AdjustDelaySlotException(ex);
			pc--;
		}
		Do_Exception(pc, ex.expEvn);
		handleException();
	}
}

static void do_sqw_mmu_no_ex(u32 addr, Sh4Context *ctx, u32 pc)
{
	try {
		ctx->doSqWrite(addr, ctx);
	} catch (SH4ThrownException& ex) {
		if (pc & 1)
		{
			// Delay slot
			AdjustDelaySlotException(ex);
			pc--;
		}
		Do_Exception(pc, ex.expEvn);
		handleException();
	}
}

// An access has faulted because its page is unknown. Doesn't return if an exception is raised.
// regs: values of x0-x30, then d0-d31. Returns the pc where to continue.
static u64 mmuPageFault(u64 *regs)
{
	const u64 hostPc = mmuFaultPc;
	const u32 vaddr = (u32)mmuFaultAddress;
	RuntimeBlockInfoPtr block = bm_GetBlock((void *)hostPc);
	if (block == nullptr)
		block = bm_GetStaleBlock((void *)hostPc);
	verify(block != nullptr);
	const DynaRBI *rbi = static_cast<const DynaRBI *>(block.get());
	const u32 offset = (u32)((u8 *)CC_RX2RW(hostPc) - (u8 *)block->code);
	const DynaRBI::MemAccess *access = nullptr;
	for (const auto& a : rbi->accesses)
		if (a.offset == offset)
		{
			access = &a;
			break;
		}
	verify(access != nullptr);
	// These registers are only written to the context if needed
	for (u32 i = access->firstUnsaved; i < (u32)access->firstUnsaved + access->unsavedCount; i++)
	{
		const Sh4RegType reg = (Sh4RegType)rbi->unsaved[i].first;
		const u32 hostReg = rbi->unsaved[i].second;
		const bool isFloat = reg >= reg_fr_0 && reg <= reg_xf_15;
		*GetRegPtr(Sh4cntx, reg) = (u32)regs[isFloat ? 31 + hostReg : hostReg];
	}
	const bool write = access->write;
	const u32 pc = access->pc;
	// The destructor isn't called if there's an exception
	block = nullptr;
	// Another view may already have this page: only the first 32 MB depend on the address space
	u32 paddr = mmuAddressLUT[vaddr >> 12];
	if (paddr == 0)
		paddr = mmuDynarecLookup(vaddr, write, pc);
	mmuFastAddPage(vaddr, paddr);

	return hostPc;
}

// Returns false if the address isn't known yet
static bool mmuSqWrite(u32 addr, Sh4Context *ctx)
{
	const u32 page = mmuFast.sq[(addr >> 12) % std::size(mmuFast.sq)];
	if (page == 0)
		return false;
	const u32 paddr = (page & ~0xfff) | (addr & 0xfe0);
	if (((paddr >> 26) & 7) != 4)
		WriteMemBlock_nommu_sq(paddr, &ctx->sq_buffer[(addr >> 5) & 1]);
	else
		TAWriteSQ(paddr, ctx->sq_buffer);
	return true;
}

class Arm64Assembler : public MacroAssembler
{
	friend class Arm64Dynarec;
	typedef void (MacroAssembler::*Arm64Op_RRO)(const Register&, const Register&, const Operand&);
	typedef void (MacroAssembler::*Arm64Op_RROF)(const Register&, const Register&, const Operand&, enum FlagsUpdate);
	typedef void (MacroAssembler::*Arm64Fop_RRR)(const VRegister&, const VRegister&, const VRegister&);

public:
	Arm64Assembler(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer)
	: Arm64Assembler(sh4ctx, codeBuffer, codeBuffer.get()) { }

	Arm64Assembler(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer, void *buffer)
	: MacroAssembler((u8 *)buffer, codeBuffer.getFreeSpace()), regalloc(this), sh4ctx(sh4ctx), codeBuffer(codeBuffer)
	{
		call_regs.push_back((const WRegister*)&w0);
		call_regs.push_back((const WRegister*)&w1);
		call_regs.push_back((const WRegister*)&w2);
		call_regs.push_back((const WRegister*)&w3);
		call_regs.push_back((const WRegister*)&w4);
		call_regs.push_back((const WRegister*)&w5);
		call_regs.push_back((const WRegister*)&w6);
		call_regs.push_back((const WRegister*)&w7);

		call_regs64.push_back((const XRegister*)&x0);
		call_regs64.push_back((const XRegister*)&x1);
		call_regs64.push_back((const XRegister*)&x2);
		call_regs64.push_back((const XRegister*)&x3);
		call_regs64.push_back((const XRegister*)&x4);
		call_regs64.push_back((const XRegister*)&x5);
		call_regs64.push_back((const XRegister*)&x6);
		call_regs64.push_back((const XRegister*)&x7);

		call_fregs.push_back(&s0);
		call_fregs.push_back(&s1);
		call_fregs.push_back(&s2);
		call_fregs.push_back(&s3);
		call_fregs.push_back(&s4);
		call_fregs.push_back(&s5);
		call_fregs.push_back(&s6);
		call_fregs.push_back(&s7);
	}

	void binaryOp_RRO(shil_opcode* op, Arm64Op_RRO arm_op, Arm64Op_RROF arm_op2)
	{
		Operand op3 = Operand(0);
		if (op->rs2.is_imm())
		{
			op3 = Operand(op->rs2._imm);
		}
		else if (op->rs2.is_r32i())
		{
			op3 = Operand(regalloc.MapRegister(op->rs2));
		}
		if (arm_op != NULL)
			((*this).*arm_op)(regalloc.MapRegister(op->rd), regalloc.MapRegister(op->rs1), op3);
		else
			((*this).*arm_op2)(regalloc.MapRegister(op->rd), regalloc.MapRegister(op->rs1), op3, LeaveFlags);
	}

	void binaryFop(shil_opcode* op, Arm64Fop_RRR arm_op)
	{
		VRegister reg1;
		VRegister reg2;
		if (op->rs1.is_imm())
		{
			Fmov(s0, reinterpret_cast<f32&>(op->rs1._imm));
			reg1 = s0;
		}
		else
		{
			reg1 = regalloc.MapVRegister(op->rs1);
		}
		if (op->rs2.is_imm())
		{
			Fmov(s1, reinterpret_cast<f32&>(op->rs2._imm));
			reg2 = s1;
		}
		else
		{
			reg2 = regalloc.MapVRegister(op->rs2);
		}
		((*this).*arm_op)(regalloc.MapVRegister(op->rd), reg1, reg2);
	}

	const Register& GenMemAddr(const shil_opcode& op, const Register* raddr = NULL)
	{
		const Register* ret_reg = raddr == NULL ? &w0 : raddr;

		if (op.rs3.is_imm())
		{
			if (regalloc.IsAllocg(op.rs1))
				Add(*ret_reg, regalloc.MapRegister(op.rs1), op.rs3._imm);
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
				Add(*ret_reg, *ret_reg, op.rs3._imm);
			}
		}
		else if (op.rs3.is_r32i())
		{
			if (regalloc.IsAllocg(op.rs1) && regalloc.IsAllocg(op.rs3))
				Add(*ret_reg, regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs3));
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
				Ldr(w8, sh4_context_mem_operand(op.rs3._reg));
				Add(*ret_reg, *ret_reg, w8);
			}
		}
		else if (!op.rs3.is_null())
		{
			die("invalid rs3");
		}
		else if (op.rs1.is_reg())
		{
			if (regalloc.IsAllocg(op.rs1))
			{
				if (raddr == NULL)
					ret_reg = &regalloc.MapRegister(op.rs1);
				else
					Mov(*ret_reg, regalloc.MapRegister(op.rs1));
			}
			else
			{
				Ldr(*ret_reg, sh4_context_mem_operand(op.rs1._reg));
			}
		}
		else
		{
			verify(op.rs1.is_imm());
			Mov(*ret_reg, op.rs1._imm);
		}

		return *ret_reg;
	}

	void compileBlock(RuntimeBlockInfo* block, bool force_checks, bool optimise)
	{
		//printf("REC-ARM64 compiling %08x\n", block->addr);
		jitWriteProtect(codeBuffer, false);
		this->block = block;
		CheckBlock(force_checks && !block->tracked, block);
		
		// run register allocator
		regalloc.DoAlloc(block);

		// scheduler
		// The call is out of line so that the common case doesn't take a branch
		Label sched_call;
		Label cycles_remaining;
		const ptrdiff_t prologueOffset = GetBuffer()->GetCursorOffset();
		// The cycle counter stays in a register between blocks
		const Register cycles = CYCLES_REG;
		Tbnz(cycles, 31, &sched_call);
		Bind(&cycles_remaining);

		Sub(cycles, cycles, block->guest_cycles);

		for (size_t i = 0; i < block->oplist.size(); i++)
		{
			shil_opcode& op  = block->oplist[i];
			regalloc.OpBegin(&op, i);

			switch (op.op)
			{
			case shop_ifb:	// Interpreter fallback
				if (op.rs1._imm)	// if NeedPC()
				{
					Mov(w10, op.rs2._imm);
					Str(w10, sh4_context_mem_operand(&sh4ctx.pc));
				}

				Mov(x0, x28);
				Mov(w1, op.rs3._imm);
				if (!mmu_enabled())
				{
					GenCallRuntime(OpDesc[op.rs3._imm]->oph);
				}
				else
				{
					Mov(x2, reinterpret_cast<uintptr_t>(*OpDesc[op.rs3._imm]->oph));	// op handler
					Mov(w3, block->vaddr + op.guest_offs - (op.delay_slot ? 1 : 0));	// pc

					GenCallRuntime(interpreter_fallback);
				}

				break;

			case shop_jcond:
			case shop_jdyn:
				{
					// The value is kept in w29 for the branching at the end of the block.
					// It isn't written to the context without mmu. See Arm64RegAlloc::Writeback()
					if (op.rs2.is_imm())
						Add(w29, regalloc.MapRegister(op.rs1), op.rs2._imm);
					else
						Mov(w29, regalloc.MapRegister(op.rs1));
					if (mmu_enabled() && !fastMmu())
						Mov(regalloc.MapRegister(op.rd), w29);
				}
				break;

			case shop_mov32:
				verify(op.rd.is_reg());
				verify(op.rs1.is_reg() || op.rs1.is_imm());

				if (regalloc.IsAllocf(op.rd))
				{
					const VRegister rd = regalloc.MapVRegister(op.rd);
					if (op.rs1.is_imm())
						Fmov(rd, reinterpret_cast<f32&>(op.rs1._imm));
					else if (regalloc.IsAllocf(op.rs1))
						Fmov(rd, regalloc.MapVRegister(op.rs1));
					else
						Fmov(rd, regalloc.MapRegister(op.rs1));
				}
				else
				{
					const Register rd = regalloc.MapRegister(op.rd);
					if (op.rs1.is_imm())
						Mov(rd, op.rs1._imm);
					else if (regalloc.IsAllocg(op.rs1))
						Mov(rd, regalloc.MapRegister(op.rs1));
					else
						Fmov(rd, regalloc.MapVRegister(op.rs1));
				}
				break;

			case shop_mov64:
				{
					verify(op.rd.is_reg());
					verify(op.rs1.is_reg() || op.rs1.is_imm());

					if (!regalloc.IsAllocf(op.rd))
					{
						verify(!regalloc.IsAllocf(op.rs1));
						shil_param_to_host_reg(op.rs1, x15);
						host_reg_to_shil_param(op.rd, x15);
					}
					else
					{
						const VRegister& rd0 = regalloc.MapVRegister(op.rd, 0);
						const VRegister& rs0 = regalloc.MapVRegister(op.rs1, 0);
						const VRegister& rd1 = regalloc.MapVRegister(op.rd, 1);
						const VRegister& rs1 = regalloc.MapVRegister(op.rs1, 1);
						if (rd0.Is(rs1))
						{
							Fmov(w0, rd0);
							Fmov(rd0, rs0);
							Fmov(rd1, w0);
						}
						else
						{
							if (!rd0.Is(rs0))
								Fmov(rd0, rs0);
							if (!rd1.Is(rs1))
								Fmov(rd1, rs1);
						}
					}
				}
				break;

			case shop_readm:
				GenReadMemory(op, i, optimise);
				break;

			case shop_writem:
				GenWriteMemory(op, i, optimise);
				break;

			case shop_sync_sr:
				GenCallRuntime(UpdateSR);
				break;
			case shop_sync_fpscr:
				Mov(x0, x28);
				GenCallRuntime(Sh4Context::UpdateFPSCR);
				break;

			case shop_swaplb:
				{
					const Register rs1 = regalloc.MapRegister(op.rs1);
					const Register rd = regalloc.MapRegister(op.rd);
					Mov(w9, Operand(rs1, LSR, 16));
					Rev16(rd, rs1);
					Bfi(rd, w9, 16, 16);
				}
				break;

			case shop_neg:
				Neg(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;
			case shop_not:
				Mvn(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;

			case shop_and:
				binaryOp_RRO(&op, &MacroAssembler::And, NULL);
				break;
			case shop_or:
				binaryOp_RRO(&op, &MacroAssembler::Orr, NULL);
				break;
			case shop_xor:
				binaryOp_RRO(&op, &MacroAssembler::Eor, NULL);
				break;
			case shop_add:
				binaryOp_RRO(&op, NULL, &MacroAssembler::Add);
				break;
			case shop_sub:
				binaryOp_RRO(&op, NULL, &MacroAssembler::Sub);
				break;
			case shop_shl:
				if (op.rs2.is_imm())
					Lsl(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Lsl(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;
			case shop_shr:
				if (op.rs2.is_imm())
					Lsr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Lsr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;
			case shop_sar:
				if (op.rs2.is_imm())
					Asr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Asr(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;
			case shop_ror:
				if (op.rs2.is_imm())
					Ror(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), op.rs2._imm);
				else if (op.rs2.is_reg())
					Ror(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), regalloc.MapRegister(op.rs2));
				break;

			case shop_adc:
				{
					Register reg1;
					Operand op2 = Operand(0);
					Register reg3;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
						op2 = Operand(op.rs2.imm_value());
					else
						op2 = regalloc.MapRegister(op.rs2);
					if (op.rs3.is_imm())
					{
						Mov(w1, op.rs3.imm_value());
						reg3 = w1;
					}
					else
					{
						reg3 = regalloc.MapRegister(op.rs3);
					}
					Cmp(reg3, 1);	// C = rs3
					Adcs(regalloc.MapRegister(op.rd), reg1, op2); // (C,rd)=rs1+rs2+rs3(C)
					Cset(regalloc.MapRegister(op.rd2), cs);	// rd2 = C
				}
				break;
			case shop_sbc:
				{
					Register reg1;
					Operand op2 = Operand(0);
					Operand op3 = Operand(0);
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
						op2 = Operand(op.rs2.imm_value());
					else
						op2 = regalloc.MapRegister(op.rs2);
					if (op.rs3.is_imm())
						op3 = Operand(op.rs3.imm_value());
					else
						op3 = regalloc.MapRegister(op.rs3);
					Cmp(wzr, op3);	// C = ~rs3
					Sbcs(regalloc.MapRegister(op.rd), reg1, op2); // (C,rd) = rs1 - rs2 - ~rs3(C)
					Cset(regalloc.MapRegister(op.rd2), cc);	// rd2 = ~C
				}
				break;
			case shop_negc:
				{
					Operand op1 = Operand(0);
					Operand op2 = Operand(0);
					if (op.rs1.is_imm())
						op1 = Operand(op.rs1.imm_value());
					else
						op1 = regalloc.MapRegister(op.rs1);
					if (op.rs2.is_imm())
						op2 = Operand(op.rs2.imm_value());
					else
						op2 = regalloc.MapRegister(op.rs2);
					Cmp(wzr, op2);	// C = ~rs2
					Sbcs(regalloc.MapRegister(op.rd), wzr, op1);	// (C,rd) = 0 - rs1 - ~rs2(C)
					Cset(regalloc.MapRegister(op.rd2), cc);			// rd2 = ~C
				}
				break;

			case shop_rocr:
				{
					Register reg1;
					Register reg2;
					if (op.rs1.is_imm())
					{
						Mov(w1, op.rs1.imm_value());
						reg1 = w1;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
					{
						Mov(w2, op.rs2.imm_value());
						reg2 = w2;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Ubfx(w0, reg1, 0, 1);										// w0 = rs1[0] (new C)
					const Register rd = regalloc.MapRegister(op.rd);
					Mov(rd, Operand(reg1, LSR, 1));	// rd = rs1 >> 1
					Bfi(rd, reg2, 31, 1);				// rd |= C << 31
					Mov(regalloc.MapRegister(op.rd2), w0);						// rd2 = w0 (new C)
				}
				break;
			case shop_rocl:
				{
					Register reg1;
					Register reg2;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
					{
						Mov(w1, op.rs2.imm_value());
						reg2 = w1;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Tst(reg1, 0x80000000);						// Z = ~rs1[31]
					Orr(regalloc.MapRegister(op.rd), reg2, Operand(reg1, LSL, 1)); // rd = rs1 << 1 | rs2(C)
					Cset(regalloc.MapRegister(op.rd2), ne);		// rd2 = ~Z(C)
				}
				break;

			case shop_shld:
			case shop_shad:
				{
					Register reg1;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					// rs2 >= 0: rd = rs1 << (rs2 & 31)
					// rs2 < 0:  rd = rs1 >> (32 - (rs2 & 31)) == (rs1 >> 1) >> (~rs2 & 31)
					const Register rs2 = regalloc.MapRegister(op.rs2);
					Mvn(w1, rs2);
					if (op.op == shop_shld)
					{
						Lsr(w2, reg1, 1);
						Lsr(w1, w2, w1);
					}
					else
					{
						Asr(w2, reg1, 1);
						Asr(w1, w2, w1);
					}
					Lsl(w2, reg1, rs2);
					Cmp(rs2, 0);
					Csel(regalloc.MapRegister(op.rd), w2, w1, ge);
				}
				break;

			case shop_test:
			case shop_seteq:
			case shop_setge:
			case shop_setgt:
			case shop_setae:
			case shop_setab:
				{
					const Register rs1 = regalloc.MapRegister(op.rs1);
					if (op.op == shop_test)
					{
						if (op.rs2.is_imm())
							Tst(rs1, op.rs2._imm);
						else
							Tst(rs1, regalloc.MapRegister(op.rs2));
					}
					else
					{
						if (op.rs2.is_imm())
							Cmp(rs1, op.rs2._imm);
						else
							Cmp(rs1, regalloc.MapRegister(op.rs2));
					}

					static const Condition shop_conditions[] = { eq, eq, ge, gt, hs, hi };

					Cset(regalloc.MapRegister(op.rd), shop_conditions[op.op - shop_test]);
				}
				break;
			case shop_setpeq:
				{
					Register reg1;
					Register reg2;
					if (op.rs1.is_imm())
					{
						Mov(w0, op.rs1.imm_value());
						reg1 = w0;
					}
					else
					{
						reg1 = regalloc.MapRegister(op.rs1);
					}
					if (op.rs2.is_imm())
					{
						Mov(w1, op.rs2.imm_value());
						reg2 = w1;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Eor(w1, reg1, reg2);
					// Look for a zero byte: (v - 0x01010101) & ~v & 0x80808080
					Mov(w2, 0x01010101);
					Sub(w2, w1, w2);
					Bic(w2, w2, w1);
					Tst(w2, 0x80808080);
					Cset(regalloc.MapRegister(op.rd), ne);
				}
				break;

			case shop_mul_u16:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Uxth(w10, regalloc.MapRegister(op.rs1));
					Uxth(w11, reg2);
					Mul(regalloc.MapRegister(op.rd), w10, w11);
				}
				break;
			case shop_mul_s16:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Sxth(w10, regalloc.MapRegister(op.rs1));
					Sxth(w11, reg2);
					Mul(regalloc.MapRegister(op.rd), w10, w11);
				}
				break;
			case shop_mul_i32:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					Mul(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1), reg2);
				}
				break;
			case shop_mul_u64:
			case shop_mul_s64:
				{
					Register reg2;
					if (op.rs2.is_imm())
					{
						Mov(w0, op.rs2.imm_value());
						reg2 = w0;
					}
					else
					{
						reg2 = regalloc.MapRegister(op.rs2);
					}
					const Register& rd_xreg = regalloc.MapRegister(op.rd).X();
					if (op.op == shop_mul_u64)
						Umull(rd_xreg, regalloc.MapRegister(op.rs1), reg2);
					else
						Smull(rd_xreg, regalloc.MapRegister(op.rs1), reg2);
					const Register& rd2_xreg = regalloc.MapRegister(op.rd2).X();
					Lsr(rd2_xreg, rd_xreg, 32);
				}
				break;

			case shop_pref:
				{
					Label not_sqw;
					if (op.rs1.is_imm())
						Mov(w0, op.rs1._imm);
					else
					{
						if (regalloc.IsAllocg(op.rs1))
							Lsr(w1, regalloc.MapRegister(op.rs1), 26);
						else
						{
							Ldr(w0, sh4_context_mem_operand(op.rs1._reg));
							Lsr(w1, w0, 26);
						}
						Cmp(w1, 0x38);
						B(&not_sqw, ne);
						if (regalloc.IsAllocg(op.rs1))
							Mov(w0, regalloc.MapRegister(op.rs1));
					}

					Mov(x1, x28);
					if (fastMmu())
					{
						GenCallRuntime(mmuSqWrite);
						addMmuMiss(op, MmuMiss::StoreQueue);
						Cbz(w0, &mmuMisses.back().miss);
						Bind(&mmuMisses.back().done);
					}
					else if (mmu_enabled())
					{
						Mov(w2, block->vaddr + op.guest_offs - (op.delay_slot ? 1 : 0));	// pc
						GenCallRuntime(do_sqw_mmu_no_ex);
					}
					else
					{
						Ldr(x9, sh4_context_mem_operand(&sh4ctx.doSqWrite));
						SaveCycles();
						Blr(x9);
						LoadCycles();
					}
					Bind(&not_sqw);
				}
				break;

			case shop_ext_s8:
				Sxtb(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;
			case shop_ext_s16:
				Sxth(regalloc.MapRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;

			case shop_xtrct:
				{
					const Register rd = regalloc.MapRegister(op.rd);
					Register rs1;
					if (op.rs1.is_imm()) {
						rs1 = w1;
						Mov(rs1, op.rs1._imm);
					}
					else
					{
						rs1 = regalloc.MapRegister(op.rs1);
					}
					Register rs2;
					if (op.rs2.is_imm()) {
						rs2 = w2;
						Mov(rs2, op.rs2._imm);
					}
					else
					{
						rs2 = regalloc.MapRegister(op.rs2);
					}
					if (rd.Is(rs1))
					{
						verify(!rd.Is(rs2));
						Lsr(rd, rs1, 16);
						Lsl(w0, rs2, 16);
					}
					else
					{
						Lsl(rd, rs2, 16);
						Lsr(w0, rs1, 16);
					}
					Orr(rd, rd, w0);
				}
				break;

			//
			// FPU
			//

			case shop_fadd:
				binaryFop(&op, &MacroAssembler::Fadd);
				break;
			case shop_fsub:
				binaryFop(&op, &MacroAssembler::Fsub);
				break;
			case shop_fmul:
				binaryFop(&op, &MacroAssembler::Fmul);
				break;
			case shop_fdiv:
				binaryFop(&op, &MacroAssembler::Fdiv);
				break;

			case shop_fabs:
				Fabs(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
				break;
			case shop_fneg:
				Fneg(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
				break;
			case shop_fsqrt:
				Fsqrt(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs1));
				break;

			case shop_fmac:
				Fmadd(regalloc.MapVRegister(op.rd), regalloc.MapVRegister(op.rs3), regalloc.MapVRegister(op.rs2), regalloc.MapVRegister(op.rs1));
				break;

			case shop_fsrra:
				Fsqrt(s0, regalloc.MapVRegister(op.rs1));
				Fmov(s1, 1.f);
				Fdiv(regalloc.MapVRegister(op.rd), s1, s0);
				break;

			case shop_fsetgt:
			case shop_fseteq:
				Fcmp(regalloc.MapVRegister(op.rs1), regalloc.MapVRegister(op.rs2));
				Cset(regalloc.MapRegister(op.rd), op.op == shop_fsetgt ? gt : eq);
				break;

			case shop_fsca:
				Mov(x1, reinterpret_cast<uintptr_t>(&sin_table));
				if (op.rs1.is_reg())
					Add(x1, x1, Operand(regalloc.MapRegister(op.rs1), UXTH, 3));
				else
					Add(x1, x1, Operand(op.rs1.imm_value() << 3));
				if (regalloc.IsAllocf(op.rd))
				{
					Ldp(regalloc.MapVRegister(op.rd, 0), regalloc.MapVRegister(op.rd, 1), MemOperand(x1));
				}
				else
				{
					Ldr(x2, MemOperand(x1));
					Str(x2, sh4_context_mem_operand(op.rd._reg));
				}
				break;

			// Products of single precision values are exact in double precision, so these give the same
			// results as the canonical implementations.
			case shop_fipr:
				Ldr(q0, sh4_context_vec_operand(op.rs1));
				Fcvtl(v2.V2D(), v0.V2S());
				Fcvtl2(v3.V2D(), v0.V4S());
				if (op.rs1._reg == op.rs2._reg)
				{
					Fmul(v0.V2D(), v2.V2D(), v2.V2D());
					Fmul(v1.V2D(), v3.V2D(), v3.V2D());
				}
				else
				{
					Ldr(q1, sh4_context_vec_operand(op.rs2));
					Fcvtl(v4.V2D(), v1.V2S());
					Fcvtl2(v5.V2D(), v1.V4S());
					Fmul(v0.V2D(), v2.V2D(), v4.V2D());
					Fmul(v1.V2D(), v3.V2D(), v5.V2D());
				}
				// Add in order: ((0 + 1) + 2) + 3
				Faddp(d2, v0.V2D());
				Fadd(d2, d2, d1);
				Mov(d3, v1.V2D(), 1);
				Fadd(d2, d2, d3);
				Fcvt(regalloc.MapVRegister(op.rd), d2);
				break;

			case shop_ftrv:
				Ldr(q0, sh4_context_vec_operand(op.rs1));
				Add(x9, x28, getRegOffset(op.rs2._reg));
				Ldp(q1, q2, MemOperand(x9));
				Ldp(q3, q4, MemOperand(x9, 32));
				Fcvtl(v5.V2D(), v0.V2S());			// v5: fn[0], fn[1]
				Fcvtl2(v0.V2D(), v0.V4S());			// v0: fn[2], fn[3]
				Fcvtl(v16.V2D(), v1.V2S());
				Fcvtl2(v17.V2D(), v1.V4S());
				Fcvtl(v18.V2D(), v2.V2S());
				Fcvtl2(v19.V2D(), v2.V4S());
				Fcvtl(v20.V2D(), v3.V2S());
				Fcvtl2(v21.V2D(), v3.V4S());
				Fcvtl(v22.V2D(), v4.V2S());
				Fcvtl2(v23.V2D(), v4.V4S());
				Fmul(v6.V2D(), v16.V2D(), v5.D(), 0);
				Fmul(v7.V2D(), v17.V2D(), v5.D(), 0);
				Fmla(v6.V2D(), v18.V2D(), v5.D(), 1);
				Fmla(v7.V2D(), v19.V2D(), v5.D(), 1);
				Fmla(v6.V2D(), v20.V2D(), v0.D(), 0);
				Fmla(v7.V2D(), v21.V2D(), v0.D(), 0);
				Fmla(v6.V2D(), v22.V2D(), v0.D(), 1);
				Fmla(v7.V2D(), v23.V2D(), v0.D(), 1);
				Fcvtn(v0.V2S(), v6.V2D());
				Fcvtn2(v0.V4S(), v7.V2D());
				Str(q0, sh4_context_vec_operand(op.rd));
				break;

			case shop_frswap:
				Add(x9, x28, op.rs1.reg_offset());
				Add(x10, x28, op.rd.reg_offset());
				Ld4(v0.V2D(), v1.V2D(), v2.V2D(), v3.V2D(), MemOperand(x9));
				Ld4(v4.V2D(), v5.V2D(), v6.V2D(), v7.V2D(), MemOperand(x10));
				St4(v4.V2D(), v5.V2D(), v6.V2D(), v7.V2D(), MemOperand(x9));
				St4(v0.V2D(), v1.V2D(), v2.V2D(), v3.V2D(), MemOperand(x10));
				break;

			case shop_cvt_f2i_t:
				{
					const VRegister& from = regalloc.MapVRegister(op.rs1);
					const Register& to = regalloc.MapRegister(op.rd);
					Fcvtzs(to, from);
					Mov(w0, 0x7FFFFF80);
					Cmp(to, w0);
					Mov(w0, 0x7FFFFFFF);
					Csel(to, w0, to, gt);
					Fcmp(from, from);
					Mov(w0, 0x80000000);
					Csel(to, to, w0, vc);
				}
				break;

			case shop_cvt_i2f_n:
			case shop_cvt_i2f_z:
				Scvtf(regalloc.MapVRegister(op.rd), regalloc.MapRegister(op.rs1));
				break;

			default:
				shil_chf[op.op](&op);
				break;
			}
			regalloc.OpEnd(&op);
		}
		DynaRBI *rbi = static_cast<DynaRBI *>(block);
		rbi->condReg = -1;
		rbi->fastMmu = fastMmu();
		// With the mmu, only blocks in the same page can be linked
		rbi->shortBranch = !mmu_enabled() || (fastMmu() && block->BranchBlock >> 12 == block->vaddr >> 12);
		rbi->shortNext = !mmu_enabled() || (fastMmu() && block->NextBlock >> 12 == block->vaddr >> 12);
		if (block->BlockType == BET_Cond_0 || block->BlockType == BET_Cond_1)
		{
			// Use the value in the host register instead of loading back what was just stored
			if (block->has_jcond)
				rbi->condReg = 29;
			else
			{
				shil_param srT(reg_sr_T);
				if (regalloc.IsAllocg(srT))
					rbi->condReg = regalloc.MapRegister(srT).GetCode();
			}
		}
		regalloc.Cleanup();

		block->relink_offset = (u32)GetBuffer()->GetCursorOffset();
		block->relink_data = 0;

		RelinkBlock(block);

		Bind(&sched_call);
		Mov(w0, block->vaddr);
		GenCall(arm64_intc_sched);
		B(&cycles_remaining);
		GenMmuMisses();
		if (force_checks && block->tracked)
		{
			verify(prologueOffset == 0);
			rbi->checkOffset = (u32)GetBuffer()->GetCursorOffset();
			CheckBlock(true, block);
			// This replaces the first instruction
			Tbnz(CYCLES_REG, 31, &sched_call);
			B(&cycles_remaining);
		}

		FinalizeCode();
		if (fastMmu())
			FinishMmuBlock(rbi, prologueOffset, block->relink_offset, optimise);
		mmuMisses.clear();
		if (optimise && !mmu_enabled() && addrspace::virtmemEnabled() && addrspace::fullSpace)
			ScheduleBlock(prologueOffset, block->relink_offset);
		Finalize();
		jitWriteProtect(codeBuffer, true);
	}

	void LoadView()
	{
		Ldr(x27, MemOperand(x28, MmuViewOffset));
	}

	void SaveCycles()
	{
		Str(CYCLES_REG, sh4_context_mem_operand(&sh4ctx.cycle_counter));
	}

	void LoadCycles()
	{
		Ldr(CYCLES_REG, sh4_context_mem_operand(&sh4ctx.cycle_counter));
	}

	// Schedule the block and record the accesses
	void FinishMmuBlock(DynaRBI *rbi, ptrdiff_t prologueOffset, ptrdiff_t bodyEnd, bool optimise)
	{
		// The body starts after the tbnz
		const u32 bodyStart = (u32)prologueOffset / 4 + 1;
		u32 *code = GetBuffer()->GetOffsetAddress<u32 *>(0);
		std::vector<Arm64Scheduler::MmuAccess> accesses;
		for (const MmuMiss& miss : mmuMisses)
		{
			if (miss.type == MmuMiss::StoreQueue)
				continue;
			u64 mask = 0;
			for (const auto& [reg, hostReg] : miss.unsaved)
				mask |= Arm64Scheduler::regMask(hostReg, reg >= reg_fr_0 && reg <= reg_xf_15);
			accesses.push_back({ miss.index - bodyStart, miss.length, mask });
		}
		if (optimise)
		{
			Arm64Scheduler scheduler(offsetof(Sh4Context, xf), offsetof(Sh4Context, fpscr), CYCLES_REG.GetCode());
			scheduler.run(code + bodyStart, code + bodyEnd / 4, accesses);
		}
		size_t i = 0;
		for (const MmuMiss& miss : mmuMisses)
		{
			if (miss.type == MmuMiss::StoreQueue)
				continue;
			const auto& access = accesses[i++];
			const u16 firstUnsaved = (u16)rbi->unsaved.size();
			for (const auto& [reg, hostReg] : miss.unsaved)
				if (reg != reg_pc_dyn)
					rbi->unsaved.emplace_back((u8)reg, (u8)hostReg);
			rbi->accesses.push_back({ (bodyStart + access.index + access.length - 1) * 4, miss.pc, firstUnsaved,
				(u8)(rbi->unsaved.size() - firstUnsaved), miss.type == MmuMiss::Write });
		}
		rbi->accesses.shrink_to_fit();
		rbi->unsaved.shrink_to_fit();
	}

	void ScheduleBlock(ptrdiff_t prologueOffset, ptrdiff_t bodyEnd)
	{
		u32 *prologue = GetBuffer()->GetOffsetAddress<u32 *>(prologueOffset);
		u32 *end = GetBuffer()->GetOffsetAddress<u32 *>(bodyEnd);
		// The body starts after the tbnz
		Arm64Scheduler scheduler(offsetof(Sh4Context, xf), offsetof(Sh4Context, fpscr), CYCLES_REG.GetCode());
		scheduler.run(prologue + 1, end);
	}

	void canonStart(const shil_opcode *op)
	{
		CC_pars.clear();
	}

	void canonParam(const shil_opcode& op, const shil_param *prm, CanonicalParamType tp)
	{
		switch (tp)
		{

		case CPT_u32:
		case CPT_ptr:
		case CPT_f32:
		case CPT_sh4ctx:
		{
			CC_PS t = { tp, prm };
			CC_pars.push_back(t);
		}
		break;

		case CPT_u64rvL:
		case CPT_u32rv:
			host_reg_to_shil_param(*prm, w0);
			break;

		case CPT_u64rvH:
			Lsr(x10, x0, 32);
			host_reg_to_shil_param(*prm, w10);
			break;

		case CPT_f32rv:
			host_reg_to_shil_param(*prm, s0);
			break;
		}
	}

	void canonCall(const shil_opcode *op, void *function)
	{
		int regused = 0;
		int fregused = 0;

		// Args are pushed in reverse order by shil_canonical
		for (int i = CC_pars.size(); i-- > 0;)
		{
			verify(fregused < (int)call_fregs.size() && regused < (int)call_regs.size());
			const shil_param& prm = *CC_pars[i].prm;
			switch (CC_pars[i].type)
			{
			// push the params
			case CPT_u32:
				shil_param_to_host_reg(prm, *call_regs[regused++]);
				break;

			case CPT_f32:
				if (prm.is_reg())
					Fmov(*call_fregs[fregused], regalloc.MapVRegister(prm));
				else if (prm.is_imm())
					Fmov(*call_fregs[fregused], reinterpret_cast<const f32&>(prm._imm));
				else
					verify(prm.is_null());
				fregused++;
				break;

			case CPT_ptr:
				verify(prm.is_reg());
				// push the ptr itself
				Mov(*call_regs64[regused++], reinterpret_cast<uintptr_t>(prm.reg_ptr(sh4ctx)));
				break;

			case CPT_sh4ctx:
				Mov(*call_regs64[regused++], reinterpret_cast<uintptr_t>(&sh4ctx));
				break;

			case CPT_u32rv:
			case CPT_u64rvL:
			case CPT_u64rvH:
			case CPT_f32rv:
				// return values are handled in canonParam()
				break;
			}
		}
		GenCallRuntime((void (*)())function);
		for (const CC_PS& ccParam : CC_pars)
		{
			const shil_param& prm = *ccParam.prm;
			if (ccParam.type == CPT_ptr && prm.count() == 2 && regalloc.IsAllocf(prm) && (op->rd._reg == prm._reg || op->rd2._reg == prm._reg))
			{
				// fsca rd param is a pointer to a 64-bit reg so reload the regs if allocated
				Ldr(regalloc.MapVRegister(prm, 0), sh4_context_mem_operand(prm._reg));
				Ldr(regalloc.MapVRegister(prm, 1), sh4_context_mem_operand((Sh4RegType)(prm._reg + 1)));
			}
		}
	}

	MemOperand sh4_context_mem_operand(void *p)
	{
		u32 offset = (u8*)p - (u8*)&sh4ctx;
		verify((offset & 3) == 0 && offset <= 16380);	// FIXME 64-bit regs need multiple of 8 up to 32760
		return MemOperand(x28, offset);
	}
	MemOperand sh4_context_mem_operand(Sh4RegType reg)
	{
		u32 offset = getRegOffset(reg);
		verify((offset & 3) == 0 && offset <= 16380);	// FIXME 64-bit regs need multiple of 8 up to 32760
		return MemOperand(x28, offset);
	}

	MemOperand sh4_context_vec_operand(const shil_param& param)
	{
		// Might not be 16-byte aligned in which case the assembler uses another form
		return MemOperand(x28, getRegOffset(param._reg));
	}

	void GenReadMemorySlow(u32 size)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		switch (size)
		{
		case 1:
			GenCallRuntime(addrspace::read8SX32);
			break;

		case 2:
			GenCallRuntime(addrspace::read16SX32);
			break;

		case 4:
			GenCallRuntime(addrspace::read32);
			break;

		case 8:
			GenCallRuntime(addrspace::read64);
			break;

		default:
			die("1..8 bytes");
			break;
		}
		EnsureCodeSize(start_instruction, read_memory_rewrite_size);
	}

	void GenWriteMemorySlow(u32 size)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		switch (size)
		{
		case 1:
			Uxtb(w1, w1);
			GenCallRuntime(addrspace::write8);
			break;

		case 2:
			Uxth(w1, w1);
			GenCallRuntime(addrspace::write16);
			break;

		case 4:
			GenCallRuntime(addrspace::write32);
			break;

		case 8:
			GenCallRuntime(addrspace::write64);
			break;

		default:
			die("1..8 bytes");
			break;
		}
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);
	}

	void Mov_2ops(const Register& rd, uint64_t imm)
	{
		int ops = MoveImmediateHelper(this, rd, imm);
		verify(ops == 1 || ops == 2);
		if (ops == 1)
			Nop();
	}

	// Number of instructions reserved for each static exit of a block
	static int blockExitSize(RuntimeBlockInfo *block, bool branch) {
		const DynaRBI *rbi = static_cast<DynaRBI *>(block);
		return (branch ? rbi->shortBranch : rbi->shortNext) ? 1 : 4;
	}

	// Jump to the block at the virtual address in w29
	void GenMmuJump()
	{
		Label miss;
		Sub(x2, x27, addrspace::ViewJumpOffset);
		static_assert(MmuFastTables::JumpCount == 1 << 14 && sizeof(MmuFastTables::Jump) == 16);
		Eor(w1, w29, Operand(w29, LSR, 12));
		Ubfx(w1, w1, 1, 14);
		Add(x1, x2, Operand(x1, LSL, 4));
		Ldp(x0, x15, MemOperand(x1));
		Cmp(x0, x29);
		B(ne, &miss);
		Br(x15);
		Bind(&miss);
	}
	static constexpr int MmuJumpSize = 8;

	void GenBlockExit(RuntimeBlockInfo *block, bool branch)
	{
		const ptrdiff_t endOffset = GetBuffer()->GetCursorOffset() + blockExitSize(block, branch) * kInstructionSize;
		const bool shortExit = blockExitSize(block, branch) == 1;
		const bool fastMmuBlock = static_cast<DynaRBI *>(block)->fastMmu;
		RuntimeBlockInfo *target = branch ? block->pBranchBlock : block->pNextBlock;
#ifdef NO_BLOCK_LINKING
		const bool linking = false;
#else
		const bool linking = true;
#endif
		// The CpuRunning tests are needed when transitioning to disabled mmu
		if (linking && target != nullptr)
			GenBranch((DynaCode *)target->code);
		else if (linking && shortExit && fastMmuBlock == fastMmu() && sh4ctx.CpuRunning)
			GenCall(branch ? linkBlockBranchStub : linkBlockNextStub);
		else if (shortExit)
			GenCall(branch ? exitBlockBranchStub : exitBlockNextStub);
		else
		{
			Mov_2ops(w29, branch ? block->BranchBlock : block->NextBlock);
			if (fastMmuBlock)
				GenBranch(mmuJumpStub);
			else
			{
				Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
				GenBranch(arm64_no_update);
			}
		}
		while (GetBuffer()->GetCursorOffset() < endOffset)
			Nop();
	}

	u32 RelinkBlock(RuntimeBlockInfo *block)
	{
		ptrdiff_t start_offset = GetBuffer()->GetCursorOffset();
		switch (block->BlockType)
		{

		case BET_StaticJump:
		case BET_StaticCall:
			// next_pc = block->BranchBlock;
			GenBlockExit(block, true);
			break;

		case BET_Cond_0:
		case BET_Cond_1:
			{
				// next_pc = next_pc_value;
				// if (*jdyn == 0)
				//   next_pc = branch_pc_value;

				const int condReg = static_cast<DynaRBI *>(block)->condReg;
				Register cond = w11;
				if (condReg != -1)
					cond = Register(condReg, 32);
				else if (block->has_jcond)
					Ldr(w11, sh4_context_mem_operand(&sh4ctx.jdyn));
				else
					Ldr(w11, sh4_context_mem_operand(&sh4ctx.sr.T));

				// The code must always have the same size
				const ptrdiff_t endOffset = GetBuffer()->GetCursorOffset() + (1 + blockExitSize(block, true) + blockExitSize(block, false)) * kInstructionSize;
				bool branchDone = false;
#ifndef NO_BLOCK_LINKING
				if (block->pBranchBlock != NULL)
				{
					// Branch directly to the target if it's close enough
					const ptrdiff_t offset = (uintptr_t)block->pBranchBlock->code - GetCursorAddress<uintptr_t>();
					if (offset >= -1024 * 1024 && offset < 1024 * 1024)
					{
						if (block->BlockType & 1)
							cbnz(cond, offset >> 2);
						else
							cbz(cond, offset >> 2);
						branchDone = true;
					}
				}
#endif
				if (!branchDone)
				{
					Label branch_not_taken;
					if (block->BlockType & 1)
						Cbz(cond, &branch_not_taken);
					else
						Cbnz(cond, &branch_not_taken);
					GenBlockExit(block, true);
					Bind(&branch_not_taken);
				}
				GenBlockExit(block, false);
				// Never executed
				while (GetBuffer()->GetCursorOffset() < endOffset)
					Nop();
			}
			break;

		case BET_DynamicJump:
		case BET_DynamicCall:
		case BET_DynamicRet:
			// next_pc = *jdyn;

			if (static_cast<DynaRBI *>(block)->fastMmu)
			{
				ptrdiff_t start = GetBuffer()->GetCursorOffset();
				GenMmuJump();
				verify(GetBuffer()->GetCursorOffset() - start == MmuJumpSize * kInstructionSize);
				GenBranch(arm64_no_update);
				break;
			}
			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
			if (!mmu_enabled() && sh4ctx.CpuRunning)
			{
				ptrdiff_t start = GetBuffer()->GetCursorOffset();
				// TODO Call no_update instead (and check CpuRunning less frequently?)
				Ldr(x2, MemOperand(sp, FRAME_FPCB));
				if (RAM_SIZE == 32_MB)
					Ubfx(w1, w29, 1, 24);
				else
					Ubfx(w1, w29, 1, 23);
				Ldr(x15, MemOperand(x2, x1, LSL, 3));	// Get block entry point
				Br(x15);
				// sadly no any easy way to check this at compile time
				verify(GetBuffer()->GetCursorOffset() - start == 4 * 4);
			}
			else
			{
				GenBranch(arm64_no_update);
				for (int i = 0 ; i < 3; i++)
					Nop();
			}

			break;

		case BET_DynamicIntr:
		case BET_StaticIntr:
			if (block->BlockType == BET_StaticIntr)
				// next_pc = next_pc_value;
				Mov(w29, block->NextBlock);
			// else next_pc = *jdyn (already in w29)

			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));

			GenCallRuntime(UpdateINTC);

			Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
			GenBranch(arm64_no_update);

			break;

		default:
			die("Invalid block end type");
		}

		return GetBuffer()->GetCursorOffset() - start_offset;
	}

	void Finalize(bool rewrite = false)
	{
		Label code_end;
		Bind(&code_end);

		FinalizeCode();

		if (!rewrite)
		{
			block->code = GetBuffer()->GetStartAddress<DynarecCodeEntryPtr>();
			block->host_code_size = GetBuffer()->GetSizeInBytes();
			block->host_opcodes = GetLabelAddress<u32*>(&code_end) - GetBuffer()->GetStartAddress<u32*>();

			codeBuffer.advance(block->host_code_size);
		}

		// Flush and invalidate caches
		virtmem::flush_cache(
			CC_RW2RX(GetBuffer()->GetStartAddress<void*>()), CC_RW2RX(GetBuffer()->GetEndAddress<void*>()),
			GetBuffer()->GetStartAddress<void*>(), GetBuffer()->GetEndAddress<void*>());
#if 0
		if (rewrite && block != NULL)
		{
			INFO_LOG(DYNAREC, "BLOCK %08x", block->vaddr);
			Instruction* instr_start = (Instruction*)block->code;
//			Instruction* instr_end = GetLabelAddress<Instruction*>(&code_end);
			Instruction* instr_end = (Instruction*)((u8 *)block->code + block->host_code_size);
			Decoder decoder;
			Disassembler disasm;
			decoder.AppendVisitor(&disasm);
			Instruction* instr;
			for (instr = instr_start; instr < instr_end; instr += kInstructionSize) {
				decoder.Decode(instr);
				INFO_LOG(DYNAREC, "VIXL  %p:  %s",
						   reinterpret_cast<void*>(instr),
						   disasm.GetOutput());
			}
		}
#endif
	}

	void GenMainloop()
	{
		Label no_update;
		Label intc_sched;
		Label end_mainloop;

		// void arm64_intc_sched(u32 pc)
		arm64_intc_sched = GetCursorAddress<DynaCode *>();
		verify((void *)arm64_intc_sched == codeBuffer.getBase());
		B(&intc_sched);

		// Not yet compiled block stub
		// WARNING: this function must be at a fixed address, or transitioning to mmu will fail (switch)
		rdv_SetFailedToFindBlockHandler((void (*)())CC_RW2RX(GetCursorAddress<uintptr_t>()));
		if (mmu_enabled())
		{
			GenCallRuntime(rdv_FailedToFindBlock_pc);
		}
		else
		{
			Mov(w0, w29);
			GenCallRuntime(rdv_FailedToFindBlock);
		}
		Br(x0);

		//
		// void mainloop(void *context)
		//
		mainloop = (void (*)(void *))CC_RW2RX(GetCursorAddress<uintptr_t>());
		// For stack unwinding purposes, we pretend that the entire code block is just one function, with the same
		// unwinding instructions everywhere. This isn't true until the end of the following prolog, but exceptions
		// can only be thrown by called functions so this is good enough.
		unwinder.start(codeBuffer.getBase());

		// Save registers
		Stp(x19, x20, MemOperand(sp, -FRAME_SIZE, PreIndex));
		unwinder.allocStack(0, FRAME_SIZE);
		unwinder.saveReg(0, x19, FRAME_SIZE - 0);
		unwinder.saveReg(0, x20, FRAME_SIZE - 8);
		Stp(x21, x22, MemOperand(sp, 16));
		unwinder.saveReg(0, x21, FRAME_SIZE - 16);
		unwinder.saveReg(0, x22, FRAME_SIZE - 24);
		Stp(x23, x24, MemOperand(sp, 32));
		unwinder.saveReg(0, x23, FRAME_SIZE - 32);
		unwinder.saveReg(0, x24, FRAME_SIZE - 40);
		Stp(x25, x26, MemOperand(sp, 48));
		unwinder.saveReg(0, x25, FRAME_SIZE - 48);
		unwinder.saveReg(0, x26, FRAME_SIZE - 56);
		Stp(x27, x28, MemOperand(sp, 64));
		unwinder.saveReg(0, x27, FRAME_SIZE - 64);
		unwinder.saveReg(0, x28, FRAME_SIZE - 72);
		Stp(d14, d15, MemOperand(sp, 80));
		unwinder.saveReg(0, d14, FRAME_SIZE - 80);
		unwinder.saveReg(0, d15, FRAME_SIZE - 88);
		Stp(d8, d9, MemOperand(sp, 96));
		unwinder.saveReg(0, d8, FRAME_SIZE - 96);
		unwinder.saveReg(0, d9, FRAME_SIZE - 104);
		Stp(d10, d11, MemOperand(sp, 112));
		unwinder.saveReg(0, d10, FRAME_SIZE - 112);
		unwinder.saveReg(0, d11, FRAME_SIZE - 120);
		Stp(d12, d13, MemOperand(sp, 128));
		unwinder.saveReg(0, d12, FRAME_SIZE - 128);
		unwinder.saveReg(0, d13, FRAME_SIZE - 136);
		Stp(x29, x30, MemOperand(sp, 144));
		unwinder.saveReg(0, x29, FRAME_SIZE - 144);
		unwinder.saveReg(0, x30, FRAME_SIZE - 152);

		Sub(x0, x0, sizeof(Sh4Context));
		Label reenterLabel;
		if (mmu_enabled())
		{
			Str(x0, MemOperand(sp, FRAME_CONTEXT));

			Ldr(x0, reinterpret_cast<uintptr_t>(&jmp_stack));
			Mov(x1, sp);
			Str(x1, MemOperand(x0));

			Bind(&reenterLabel);
			Ldr(x28, MemOperand(sp, FRAME_CONTEXT));	// Set context
			if (fastMmu())
				LoadView();
			else
				Mov(x27, reinterpret_cast<uintptr_t>(mmuAddressLUT));
		}
		else
		{
			// Use x28 as sh4 context pointer
			Mov(x28, x0);
			// and x27 as the base of the virtual address space
			Add(x27, x28, sizeof(Sh4Context));
			Sub(x1, x28, offsetof(Sh4RCB, cntx));
			Str(x1, MemOperand(sp, FRAME_FPCB));
		}
		Label do_interrupts;

		// w29 is next_pc
		Ldr(w29, MemOperand(x28, offsetof(Sh4Context, pc)));

		//
		// void arm64_no_update()
		//
		LoadCycles();
		Bind(&no_update);				// next_pc _MUST_ be on w29

		SaveCycles();
		if (fastMmu())
			// Blocks don't do it
			Str(w29, sh4_context_mem_operand(&sh4ctx.pc));
		Ldr(w0, MemOperand(x28, offsetof(Sh4Context, CpuRunning)));
		Cbz(w0, &end_mainloop);
		if (!mmu_enabled())
		{
			Ldr(x2, MemOperand(sp, FRAME_FPCB));
			if (RAM_SIZE == 32_MB)
				Ubfx(w1, w29, 1, 24);	// 24+1 bits: 32 MB
			else if (RAM_SIZE == 16_MB)
				Ubfx(w1, w29, 1, 23);	// 23+1 bits: 16 MB
			else
				die("Unsupported RAM_SIZE");
			Ldr(x0, MemOperand(x2, x1, LSL, 3));
		}
		else
		{
			if (fastMmu())
				GenMmuJump();
			Mov(w0, w29);
			if (fastMmu())
				GenCallRuntime(rdv_MmuDispatch);
			else
				GenCallRuntime(bm_GetCodeByVAddr);
		}
		Br(x0);

		Bind(&end_mainloop);
		// Restore registers
		Ldp(x29, x30, MemOperand(sp, 144));
		Ldp(d12, d13, MemOperand(sp, 128));
		Ldp(d10, d11, MemOperand(sp, 112));
		Ldp(d8, d9, MemOperand(sp, 96));
		Ldp(d14, d15, MemOperand(sp, 80));
		Ldp(x27, x28, MemOperand(sp, 64));
		Ldp(x25, x26, MemOperand(sp, 48));
		Ldp(x23, x24, MemOperand(sp, 32));
		Ldp(x21, x22, MemOperand(sp, 16));
		Ldp(x19, x20, MemOperand(sp, FRAME_SIZE, PostIndex));
		Ret();

		//
		// void arm64_intc_sched(u32 pc)
		//
		Bind(&intc_sched);	// w0 is pc

		Str(w0, sh4_context_mem_operand(&sh4ctx.pc));
		if (fastMmu())
		{
			// The cpu may have been stopped a few blocks ago. Leave the time slice to the next run.
			SaveCycles();
			Ldr(w0, sh4_context_mem_operand(&sh4ctx.CpuRunning));
			Cbz(w0, &end_mainloop);
		}
		// Add timeslice to cycle counter
		Add(CYCLES_REG, CYCLES_REG, SH4_TIMESLICE);
		SaveCycles();
		Ldr(w0, sh4_context_mem_operand(&sh4ctx.CpuRunning));
		Cbz(w0, &end_mainloop);
		Mov(x29, lr);				// Save link register in case we return
		if (mmu_enabled())
			GenCallRuntime(UpdateSystem_INTC);
		else
			GenCallRuntime(idle_updateSystem);
		Cbnz(w0, &do_interrupts);
		Mov(lr, x29);
		Ret();

		Bind(&do_interrupts);
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		B(&no_update);

		//
		// Exception handler
		//
		Label handleExceptionLabel;
		Bind(&handleExceptionLabel);
		if (mmu_enabled())
		{
			Ldr(x0, reinterpret_cast<uintptr_t>(&jmp_stack));
			Ldr(x1, MemOperand(x0));
			Mov(sp, x1);
			B(&reenterLabel);
		}

		// MMU Block check: SR.FD == 1 (FPU enabled)
		// w0: vaddr
		checkBlockFpu = GetCursorAddress<DynaCode *>();
		Label fpu_enabled;
		Ldr(w10, sh4_context_mem_operand(&sh4ctx.sr.status));
		Tbz(w10, 15, &fpu_enabled);			// test SR.FD bit

		Mov(w1, Sh4Ex_FpuDisabled);	// exception code
		GenCallRuntime(Do_Exception);
		Ldr(w29, sh4_context_mem_operand(&sh4ctx.pc));
		B(&no_update);
		Bind(&fpu_enabled);
		Ret();

		// MMU Block check: pc == vaddr
		// w0: vaddr, w1: addr
		checkBlockAddr = GetCursorAddress<DynaCode *>();
		Ldr(w2, sh4_context_mem_operand(&sh4ctx.pc));
		Cmp(w2, w0);
		Mov(w0, w1);
		Label blockCheckFailLabel;
		B(&blockCheckFailLabel, ne);
		Ret();

		// Block check fail
		// w0: addr
		Bind(&blockCheckFailLabel);
		GenCallRuntime(rdv_BlockCheckFail);
		if (mmu_enabled())
		{
			Label jumpblockLabel;
			Cbnz(x0, &jumpblockLabel);
			Ldr(w0, sh4_context_mem_operand(&sh4ctx.pc));
			if (fastMmu())
				GenCallRuntime(rdv_MmuDispatch);
			else
				GenCallRuntime(bm_GetCodeByVAddr);
			Bind(&jumpblockLabel);
		}
		Br(x0);

		// Block linking stubs
		linkBlockBranchStub = GetCursorAddress<DynaCode *>();
		Label linkBlockShared;
		Mov(w1, 1);
		B(&linkBlockShared);

		linkBlockNextStub = GetCursorAddress<DynaCode *>();
		Mov(w1, 0);
		B(&linkBlockShared);

		linkBlockGenericStub = GetCursorAddress<DynaCode *>();
		Mov(w1, w29);	// djump/pc -> in case we need it ..

		Bind(&linkBlockShared);
		Sub(x0, lr, 4);	// go before the call
		GenCallRuntime(rdv_LinkBlock);	// returns an RX addr
		Br(x0);

		// Leave a block that can't be linked: cpu stopped or mmu just enabled
		exitBlockBranchStub = GetCursorAddress<DynaCode *>();
		Label exitBlockShared;
		Mov(w1, 1);
		B(&exitBlockShared);
		exitBlockNextStub = GetCursorAddress<DynaCode *>();
		Mov(w1, 0);
		Bind(&exitBlockShared);
		Sub(x0, lr, 4);
		GenCallRuntime(rdv_ExitBlock);
		B(&do_interrupts);

		if (fastMmu())
		{
			// Exits to another page. w29: virtual address
			mmuJumpStub = GetCursorAddress<DynaCode *>();
			GenMmuJump();
			B(&no_update);

			// Access to an unknown page from a stub. w14: address, x30: return address
			mmuUnknownStub = GetCursorAddress<DynaCode *>();
			Ldr(x13, reinterpret_cast<uintptr_t>(&mmuFaultAddress));
			Str(x14, MemOperand(x13));
			Ldr(x13, reinterpret_cast<uintptr_t>(&mmuFaultPc));
			Sub(x15, x30, 4);
			Str(x15, MemOperand(x13));
			// Access to an unknown page: rewriteMmu() continues here
			mmuFaultStub = GetCursorAddress<DynaCode *>();
			constexpr int SaveSize = 64 * 8;
			Sub(sp, sp, SaveSize);
			for (int i = 0; i < 30; i += 2)
				Stp(Register(i, 64), Register(i + 1, 64), MemOperand(sp, i * 8));
			Str(x30, MemOperand(sp, 30 * 8));
			for (int i = 0; i < 32; i++)
				Str(VRegister(i, 64), MemOperand(sp, (31 + i) * 8));
			Mov(x0, sp);
			GenCallRuntime(mmuPageFault);
			Mov(x17, x0);
			// The others are either saved by the function or not used across an access
			Ldp(x0, x1, MemOperand(sp));
			Ldr(x2, MemOperand(sp, 2 * 8));
			Ldp(x5, x6, MemOperand(sp, 5 * 8));
			Ldr(x7, MemOperand(sp, 7 * 8));
			Ldp(x9, x10, MemOperand(sp, 9 * 8));
			Ldp(x11, x12, MemOperand(sp, 11 * 8));
			Ldr(x30, MemOperand(sp, 30 * 8));
			Add(sp, sp, SaveSize);
			Br(x17);
		}

		// Store Queue write handlers
		Label writeStoreQueue32Label;
		Bind(&writeStoreQueue32Label);
		Lsr(x7, x0, 26);
		Cmp(x7, 0x38);
		GenBranchRuntime(addrspace::write32, Condition::ne);
		And(x0, x0, 0x3f);
		Str(w1, MemOperand(x28, x0));
		Ret();

		Label writeStoreQueue64Label;
		Bind(&writeStoreQueue64Label);
		Lsr(x7, x0, 26);
		Cmp(x7, 0x38);
		GenBranchRuntime(addrspace::write64, Condition::ne);
		And(x0, x0, 0x3f);
		Str(x1, MemOperand(x28, x0));
		Ret();

		if (!mmu_enabled() || fastMmu())
			GenMemoryStubs(&writeStoreQueue32Label, &writeStoreQueue64Label);

		FinalizeCode();
		codeBuffer.advance(GetBuffer()->GetSizeInBytes());

		size_t unwindSize = unwinder.end(codeBuffer.getSize() - 128, (ptrdiff_t)CC_RW2RX(0));
		verify(unwindSize <= 128);

		arm64_no_update = GetLabelAddress<DynaCode *>(&no_update);
		handleException = (void (*)())CC_RW2RX(GetLabelAddress<uintptr_t>(&handleExceptionLabel));
		blockCheckFail = GetLabelAddress<DynaCode *>(&blockCheckFailLabel);
		writeStoreQueue32 = GetLabelAddress<DynaCode *>(&writeStoreQueue32Label);
		writeStoreQueue64 = GetLabelAddress<DynaCode *>(&writeStoreQueue64Label);

		// Flush and invalidate caches
		virtmem::flush_cache(
			CC_RW2RX(GetBuffer()->GetStartAddress<void*>()), CC_RW2RX(GetBuffer()->GetEndAddress<void*>()),
			GetBuffer()->GetStartAddress<void*>(), GetBuffer()->GetEndAddress<void*>());
	}

	void GenMemoryStubs(Label *storeQueue32, Label *storeQueue64)
	{
		// Reads. w0: address
		auto readCall = [this](auto handler) {
			Str(x30, MemOperand(sp, FRAME_LR));
			GenCallRuntime(handler);
			Ldr(x30, MemOperand(sp, FRAME_LR));
		};
		for (int i = 0; i < STUB_GREGS; i++)
		{
			const Register reg(FIRST_GREG + i, 32);
			readStub[0][i] = GetCursorAddress<DynaCode *>();
			readCall(addrspace::read8SX32);
			Mov(reg, w0);
			Ret();
			readStub[1][i] = GetCursorAddress<DynaCode *>();
			readCall(addrspace::read16SX32);
			Mov(reg, w0);
			Ret();
			readStub[2][i] = GetCursorAddress<DynaCode *>();
			readCall(addrspace::read32);
			Mov(reg, w0);
			Ret();

			// Writes. The handler returns directly to the block.
			writeStub[0][i] = GetCursorAddress<DynaCode *>();
			Uxtb(w1, reg);
			GenBranchRuntime(addrspace::write8);
			writeStub[1][i] = GetCursorAddress<DynaCode *>();
			Uxth(w1, reg);
			GenBranchRuntime(addrspace::write16);
			writeStub[2][i] = GetCursorAddress<DynaCode *>();
			Mov(w1, reg);
			GenBranchRuntime(addrspace::write32);
			sqStub[i] = GetCursorAddress<DynaCode *>();
			Mov(w1, reg);
			B(storeQueue32);
		}
		for (int i = 0; i < STUB_FREGS; i++)
		{
			const VRegister reg(FIRST_FREG + i, 32);
			readStubF[i] = GetCursorAddress<DynaCode *>();
			readCall(addrspace::read32);
			Fmov(reg, w0);
			Ret();
			writeStubF[i] = GetCursorAddress<DynaCode *>();
			Fmov(w1, reg);
			GenBranchRuntime(addrspace::write32);
			sqStubF[i] = GetCursorAddress<DynaCode *>();
			Fmov(w1, reg);
			B(storeQueue32);

			for (int j = 0; j < STUB_FREGS; j++)
			{
				const VRegister reg2(FIRST_FREG + j, 32);
				readStub64[i][j] = GetCursorAddress<DynaCode *>();
				if (i == j)
					// can't happen
					continue;
				readCall(addrspace::read64);
				Fmov(reg, w0);
				Lsr(x0, x0, 32);
				Fmov(reg2, w0);
				Ret();
				writeStub64[i][j] = GetCursorAddress<DynaCode *>();
				Fmov(w1, reg);
				Fmov(w2, reg2);
				Orr(x1, x1, Operand(x2, LSL, 32));
				GenBranchRuntime(addrspace::write64);
				sqStub64[i][j] = GetCursorAddress<DynaCode *>();
				Fmov(w1, reg);
				Fmov(w2, reg2);
				Orr(x1, x1, Operand(x2, LSL, 32));
				B(storeQueue64);
				if (fastMmu())
				{
					mmuReadStub64[i][j] = GetCursorAddress<DynaCode *>();
					GenMmuStubStart(w12);
					GenCallRuntime(addrspace::read64);
					Fmov(reg, w0);
					Lsr(x0, x0, 32);
					Fmov(reg2, w0);
					GenMmuStubEnd();
					mmuWriteStub64[i][j] = GetCursorAddress<DynaCode *>();
					GenStoreQueueTest(w12, [&]() {
						Add(x13, x28, x13);
						Stp(reg, reg2, MemOperand(x13));
					});
					GenMmuStubStart(w12);
					Fmov(w1, reg);
					Fmov(w2, reg2);
					Orr(x1, x1, Operand(x2, LSL, 32));
					GenCallRuntime(addrspace::write64);
					GenMmuStubEnd();
				}
			}
		}
		if (!addrspace::fullSpace)
			return;
		if (fastMmu())
		{
			GenMmuStubs();
			return;
		}
		static_assert(STUB_GREGS == STUB_FREGS);
		for (int a = 0; a <= STUB_GREGS; a++)
		{
			const Register addr(a == 0 ? 0 : FIRST_GREG + a - 1, 32);
			for (int size = 0; size < 3; size++)
				for (int v = 0; v <= STUB_GREGS; v++)
				{
					const Register value(v == STUB_GREGS ? 1 : FIRST_GREG + v, 32);
					trackedStub[size][a][v] = GetCursorAddress<DynaCode *>();
					if (a != 0)
						Mov(w0, addr);
					if (size == 0)
					{
						Uxtb(w1, value);
						GenBranchRuntime(bm_TrackedWrite<u8>);
					}
					else if (size == 1)
					{
						Uxth(w1, value);
						GenBranchRuntime(bm_TrackedWrite<u16>);
					}
					else
					{
						if (v != STUB_GREGS)
							Mov(w1, value);
						GenBranchRuntime(bm_TrackedWrite<u32>);
					}
				}
			for (int v = 0; v < STUB_FREGS; v++)
			{
				trackedStubF[a][v] = GetCursorAddress<DynaCode *>();
				if (a != 0)
					Mov(w0, addr);
				Fmov(w1, VRegister(FIRST_FREG + v, 32));
				GenBranchRuntime(bm_TrackedWrite<u32>);
			}
		}
		for (int access = 0; access < DA_Count; access++)
			for (int a = 0; a <= STUB_GREGS; a++)
				for (int v = 0; v < STUB_GREGS; v++)
				{
					const Register addr(a == 0 ? 0 : FIRST_GREG + a - 1, 32);
					DynaCode *stub = nullptr;
					switch (access)
					{
					case DA_Read8:
					case DA_Read16:
					case DA_Read32:
						stub = readStub[access - DA_Read8][v];
						break;
					case DA_ReadF:
						stub = readStubF[v];
						break;
					case DA_Write8:
					case DA_Write16:
					case DA_Write32:
						stub = writeStub[access - DA_Write8][v];
						break;
					case DA_Sq:
						stub = writeStub[2][v];
						break;
					case DA_WriteF:
					case DA_SqF:
						stub = writeStubF[v];
						break;
					}
					directStub[access][a][v] = GetCursorAddress<DynaCode *>();
					if (access == DA_Sq || access == DA_SqF)
					{
						Label notStoreQueue;
						Lsr(w1, addr, 26);
						Cmp(w1, 0x38);
						B(&notStoreQueue, ne);
						And(x1, addr.X(), 0x3f);
						if (access == DA_Sq)
							Str(Register(FIRST_GREG + v, 32), MemOperand(x28, x1));
						else
							Str(VRegister(FIRST_FREG + v, 32), MemOperand(x28, x1));
						Ret();
						Bind(&notStoreQueue);
					}
					if (a != 0)
						Mov(w0, addr);
					GenBranch(stub);
				}
	}

	// Physical address in w0 of a virtual address. Saves the registers that must be kept.
	void GenMmuStubStart(const Register& addr)
	{
		Label known;
		Sub(x13, x27, addrspace::ViewPhysOffset);
		Mov(w14, addr);
		Lsr(w15, addr, 12);
		Ldr(w13, MemOperand(x13, x15, LSL, 2));
		Cbnz(w13, &known);
		GenBranch(mmuUnknownStub);
		Bind(&known);
		Bfxil(w13, w14, 0, 12);
		Str(x30, MemOperand(sp, FRAME_LR));
		GenSaveScratch();
		Mov(w0, w13);
	}
	void GenMmuStubEnd()
	{
		GenRestoreScratch();
		Ldr(x30, MemOperand(sp, FRAME_LR));
		Ret();
	}
	// store is called with the offset of the store queue in x13
	template<typename F>
	void GenStoreQueueTest(const Register& addr, F store)
	{
		Label notStoreQueue;
		Lsr(w13, addr, 26);
		Cmp(w13, 0x38);
		B(&notStoreQueue, ne);
		And(x13, addr.X(), 0x3f);
		store();
		Ret();
		Bind(&notStoreQueue);
	}

	void GenMmuStubs()
	{
		static const Register addrs[MMU_ADDRS] { w0, w5, w6, w7, w19, w20, w21, w22, w23, w24, w25, w26 };
		// The result must survive
		const auto endRead = [this](const Register& value) {
			if (!value.Is(w2))
			{
				Mov(value, w0);
				GenMmuStubEnd();
				return;
			}
			Mov(x14, x0);
			GenRestoreScratch();
			Mov(x2, x14);
			Ldr(x30, MemOperand(sp, FRAME_LR));
			Ret();
		};
		for (int a = 0; a < MMU_ADDRS; a++)
		{
			mmuStub[DA_Read64][a][STUB_GREGS] = GetCursorAddress<DynaCode *>();
			GenMmuStubStart(addrs[a]);
			GenCallRuntime(addrspace::read64);
			endRead(w2);
			mmuStub[DA_Write64][a][STUB_GREGS] = GetCursorAddress<DynaCode *>();
			GenStoreQueueTest(addrs[a], [&]() { Str(x2, MemOperand(x28, x13)); });
			GenMmuStubStart(addrs[a]);
			Mov(x1, x2);
			GenCallRuntime(addrspace::write64);
			GenMmuStubEnd();
		}
		for (int access = 0; access < DA_Count; access++)
		{
			if (access == DA_Sq || access == DA_SqF)
				continue;
			for (int a = 0; a < MMU_ADDRS; a++)
				for (int v = 0; v <= STUB_GREGS; v++)
				{
					const bool isFloat = access == DA_ReadF || access == DA_WriteF;
					if (v == STUB_GREGS && isFloat)
						continue;
					const Register value(v == STUB_GREGS ? 2 : FIRST_GREG + v, 32);
					const VRegister fvalue(FIRST_FREG + v, 32);
					mmuStub[access][a][v] = GetCursorAddress<DynaCode *>();
					if (access == DA_Write32)
						GenStoreQueueTest(addrs[a], [&]() { Str(value, MemOperand(x28, x13)); });
					else if (access == DA_WriteF)
						GenStoreQueueTest(addrs[a], [&]() { Str(fvalue, MemOperand(x28, x13)); });
					GenMmuStubStart(addrs[a]);
					switch (access)
					{
					case DA_Read8:
						GenCallRuntime(addrspace::read8SX32);
						endRead(value);
						continue;
					case DA_Read16:
						GenCallRuntime(addrspace::read16SX32);
						endRead(value);
						continue;
					case DA_Read32:
						GenCallRuntime(addrspace::read32);
						endRead(value);
						continue;
					case DA_ReadF:
						GenCallRuntime(addrspace::read32);
						Fmov(fvalue, w0);
						break;
					case DA_Write8:
						Uxtb(w1, value);
						GenCallRuntime(addrspace::write8);
						break;
					case DA_Write16:
						Uxth(w1, value);
						GenCallRuntime(addrspace::write16);
						break;
					case DA_Write32:
						Mov(w1, value);
						GenCallRuntime(addrspace::write32);
						break;
					case DA_WriteF:
						Fmov(w1, fvalue);
						GenCallRuntime(addrspace::write32);
						break;
					}
					GenMmuStubEnd();
				}
		}
	}

	// Physical address in w0 of a host address
	void GenPhysicalAddress(const Register& host)
	{
		Sub(x0, host, x28);
		Sub(x0, x0, sizeof(Sh4Context));
	}

	void GenWriteStoreQueue(u32 size)
	{
		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		if (size == 4)
			GenCall(writeStoreQueue32);
		else
			GenCall(writeStoreQueue64);
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);
	}

private:
	// Runtime branches/calls need to be adjusted if rx space is different to rw space.
	// Therefore can't mix GenBranch with GenBranchRuntime!

	template <typename R, typename... P>
	void GenCallRuntime(R (*function)(P...))
	{
		SaveCycles();
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(function) - reinterpret_cast<uintptr_t>(CC_RW2RX(GetBuffer()->GetStartAddress<void*>()));
		verify((offset & 3) == 0);
		if (offset < -128 * 1024 * 1024 || offset > 128 * 1024 * 1024)
		{
			Mov(x4, reinterpret_cast<uintptr_t>(function));
			Blr(x4);
		}
		else
		{
			Label function_label;
			BindToOffset(&function_label, offset);
			Bl(&function_label);
		}
		LoadCycles();
		if (fastMmu())
			// It may have changed the ASID
			LoadView();
	}

	void GenCall(DynaCode *function)
	{
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(function) - GetBuffer()->GetStartAddress<uintptr_t>();
		verify(offset >= -128 * 1024 * 1024 && offset <= 128 * 1024 * 1024);
		verify((offset & 3) == 0);
		Label function_label;
		BindToOffset(&function_label, offset);
		Bl(&function_label);
	}

   template <typename R, typename... P>
	void GenBranchRuntime(R (*target)(P...), Condition cond = al)
	{
		// Can't be a simple branch since the cycle counter must be reloaded
		Label skip;
		if (cond != al)
			B(&skip, InvertCondition(cond));
		Str(x30, MemOperand(sp, FRAME_LR));
		GenCallRuntime(target);
		Ldr(x30, MemOperand(sp, FRAME_LR));
		Ret();
		Bind(&skip);
	}

	void GenBranch(DynaCode *code, Condition cond = al)
	{
		ptrdiff_t offset = reinterpret_cast<uintptr_t>(code) - GetBuffer()->GetStartAddress<uintptr_t>();
		verify(offset >= -128 * 1024 * 1024 && offset < 128 * 1024 * 1024);
		verify((offset & 3) == 0);
		Label code_label;
		BindToOffset(&code_label, offset);
		if (cond == al)
			B(&code_label);
		else
			B(&code_label, cond);
	}

	// Code out of line for the memory accesses to unknown pages
	struct MmuMiss
	{
		enum Type { Read, Write, StoreQueue } type;		// only StoreQueue has code out of line
		int addrReg;
		u32 pc;
		shil_param address;		// store queues only
		std::vector<std::pair<Sh4RegType, u32>> unsaved;
		u32 index;			// position of the first instruction
		u32 length;			// number of instructions to keep together
		Label miss;
		Label done;
	};
	std::deque<MmuMiss> mmuMisses;

	void addMmuMiss(const shil_opcode& op, MmuMiss::Type type, int addrReg = 0)
	{
		mmuMisses.emplace_back();
		MmuMiss& miss = mmuMisses.back();
		miss.type = type;
		miss.addrReg = addrReg;
		miss.address = op.rs1;
		if (type == MmuMiss::StoreQueue && regalloc.IsAllocg(op.rs1))
			miss.addrReg = regalloc.MapRegister(op.rs1).GetCode();
		miss.pc = block->vaddr + op.guest_offs - (op.delay_slot ? (type == MmuMiss::StoreQueue ? 1 : 2) : 0);
		for (const auto& reg : regalloc.getUnsaved())
			miss.unsaved.emplace_back(reg.reg, reg.host_reg);
	}

	void GenMmuMisses()
	{
		for (MmuMiss& miss : mmuMisses)
		{
			if (miss.type != MmuMiss::StoreQueue)
				continue;
			Bind(&miss.miss);
			for (const auto& [reg, hostReg] : miss.unsaved)
			{
				if (reg >= reg_fr_0 && reg <= reg_xf_15)
					regalloc.Writeback_FPU(reg, (eFReg)hostReg);
				else
					regalloc.Writeback(reg, (eReg)hostReg);
			}
			{
				if (miss.addrReg != 0)
					Mov(w0, Register(miss.addrReg, 32));
				else if (miss.address.is_imm())
					Mov(w0, miss.address._imm);
				else
					Ldr(w0, sh4_context_mem_operand(miss.address._reg));
				Mov(x1, x28);
				Mov(w2, miss.pc);
				GenCallRuntime(do_sqw_mmu_no_ex);
			}
			B(&miss.done);
		}
	}

	// Registers used to compute the address of memory accesses. Several of them allow the scheduler to overlap the accesses.
	// The handlers don't change them. See Arm64Scheduler::MmuKept
	void GenSaveScratch()
	{
		Stp(x0, x1, MemOperand(sp, FRAME_SCRATCH));
		Stp(x2, x5, MemOperand(sp, FRAME_SCRATCH + 16));
		Stp(x6, x7, MemOperand(sp, FRAME_SCRATCH + 32));
		Stp(x9, x10, MemOperand(sp, FRAME_SCRATCH + 48));
		Str(x11, MemOperand(sp, FRAME_SCRATCH + 64));
	}
	void GenRestoreScratch()
	{
		Ldp(x0, x1, MemOperand(sp, FRAME_SCRATCH));
		Ldp(x2, x5, MemOperand(sp, FRAME_SCRATCH + 16));
		Ldp(x6, x7, MemOperand(sp, FRAME_SCRATCH + 32));
		Ldp(x9, x10, MemOperand(sp, FRAME_SCRATCH + 48));
		Ldr(x11, MemOperand(sp, FRAME_SCRATCH + 64));
	}

	const Register& nextAddressReg()
	{
		static const Register regs[] { w0, w5, w6, w7 };
		return regs[addressRegIndex++ % std::size(regs)];
	}
	const Register& nextPageReg()
	{
		static const Register regs[] { x1, x9, x10, x11 };
		return regs[pageRegIndex++ % std::size(regs)];
	}
	u32 addressRegIndex = 0;
	u32 pageRegIndex = 0;

	// Access through the view of the address space. The value is in an allocated register, or in w2/x2.
	//   ldr/str rV, [x27, wA, uxtw]		or	add xP, x27, wA, uxtw; ldp/stp s1, s2, [xP]
	// If the page isn't known, see mmuPageFault(). If it isn't memory, rewriteMmu() turns this into:
	//   bl <stub>						or	mov w12, wA; bl <stub>
	void GenMmuAccess(const shil_opcode& op)
	{
		const bool write = op.op == shop_writem;
		const shil_param& prm = write ? op.rs2 : op.rd;
		const bool pair = op.size == 8 && regalloc.IsAllocf(prm) && prm.count() == 2;
		const bool isFloat = op.size == 4 && !prm.is_imm() && regalloc.IsAllocf(prm);
		const bool allocated = op.size < 8 && !prm.is_imm() && regalloc.IsAllocg(prm);

		const Register& addr = op.rs3.is_null() && op.rs1.is_reg() && regalloc.IsAllocg(op.rs1) ? regalloc.MapRegister(op.rs1)
				: GenMemAddr(op, &nextAddressReg());
		if (write && !pair && !isFloat && !allocated)
			shil_param_to_host_reg(prm, op.size == 8 ? x2 : w2);
		addMmuMiss(op, write ? MmuMiss::Write : MmuMiss::Read);
		mmuMisses.back().index = (u32)GetBuffer()->GetCursorOffset() / 4;
		if (pair)
		{
			const Register& page = nextPageReg();
			Add(page, x27, Operand(addr, UXTW));
			if (write)
				Stp(regalloc.MapVRegister(prm, 0), regalloc.MapVRegister(prm, 1), MemOperand(page));
			else
				Ldp(regalloc.MapVRegister(prm, 0), regalloc.MapVRegister(prm, 1), MemOperand(page));
			mmuMisses.back().length = 2;
			return;
		}
		mmuMisses.back().length = 1;
		const MemOperand mem(x27, addr, UXTW);
		if (isFloat)
		{
			if (write)
				Str(regalloc.MapVRegister(prm), mem);
			else
				Ldr(regalloc.MapVRegister(prm), mem);
			return;
		}
		const Register& value = allocated ? regalloc.MapRegister(prm) : w2;
		switch (op.size)
		{
		case 1:
			if (write)
				Strb(value, mem);
			else
				Ldrsb(value, mem);
			break;
		case 2:
			if (write)
				Strh(value, mem);
			else
				Ldrsh(value, mem);
			break;
		case 4:
			if (write)
				Str(value, mem);
			else
				Ldr(value, mem);
			break;
		case 8:
			if (write)
				Str(x2, mem);
			else
				Ldr(x2, mem);
			break;
		default:
			die("Invalid size");
		}
		if (!write && !allocated)
			host_reg_to_shil_param(prm, op.size == 8 ? x2 : w2);
	}

	void genMmuLookup(const shil_opcode& op, u32 write)
	{
		if (mmu_enabled())
		{
			Label inCache;
			Label done;

			Lsr(w1, w0, 12);
			Ldr(w1, MemOperand(x27, x1, LSL, 2));
			Cbnz(w1, &inCache);
			Mov(w1, write);
			Mov(w2, block->vaddr + op.guest_offs - (op.delay_slot ? 2 : 0));	// pc
			GenCallRuntime(mmuDynarecLookup);
			B(&done);
			Bind(&inCache);
			And(w0, w0, 0xFFF);
			Orr(w0, w0, w1);
			Bind(&done);
		}
	}

	void GenReadMemory(const shil_opcode& op, size_t opid, bool optimise)
	{
		if (GenReadMemoryImmediate(op))
			return;
		if (fastMmu())
		{
			GenMmuAccess(op);
			return;
		}

		if (optimise && GenReadMemoryDirect(op))
			return;

		GenMemAddr(op, &w0);
		genMmuLookup(op, 0);

		if (!optimise || !GenReadMemoryFast(op, opid))
			GenReadMemorySlow(op.size);

		if (op.size < 8)
			host_reg_to_shil_param(op.rd, w0);
		else
			host_reg_to_shil_param(op.rd, x0);
	}

	// Return an operand for a known guest memory location. Uses reg as a scratch register.
	MemOperand GenHostAddress(const Register& reg, void *ptr, bool pair = false)
	{
		const uintptr_t offset = (uintptr_t)ptr - ((uintptr_t)&sh4ctx + sizeof(Sh4Context));
		if (!mmu_enabled() && addrspace::virtmemEnabled() && offset < 512_MB)
		{
			// Avoid literals: they waste data cache
			Mov(reg, offset);
			if (!pair)
				return MemOperand(x27, reg);
			Add(reg, x27, reg);
		}
		else
			Ldr(reg, reinterpret_cast<uintptr_t>(ptr));	// faster than Mov
		return MemOperand(reg);
	}

	bool GenReadMemoryImmediate(const shil_opcode& op)
	{
		if (!op.rs1.is_imm())
			return false;
		void *ptr;
		bool isram;
		u32 addr;
		if (!rdv_readMemImmediate(op.rs1._imm, op.size, ptr, isram, addr, block))
			return false;

		if (isram)
		{
			const MemOperand mem = GenHostAddress(x1, ptr, op.size == 8 && regalloc.IsAllocAny(op.rd));
			if (regalloc.IsAllocAny(op.rd))
			{
				switch (op.size)
				{
				case 1:
					Ldrsb(regalloc.MapRegister(op.rd), mem);
					break;

				case 2:
					Ldrsh(regalloc.MapRegister(op.rd), mem);
					break;

				case 4:
					if (op.rd.is_r32f())
						Ldr(regalloc.MapVRegister(op.rd), mem);
					else
						Ldr(regalloc.MapRegister(op.rd), mem);
					break;

				case 8:
					Ldp(regalloc.MapVRegister(op.rd, 0), regalloc.MapVRegister(op.rd, 1), mem);
					break;

				default:
					die("Invalid size");
					break;
				}
			}
			else
			{
				switch (op.size)
				{
				case 1:
					Ldrsb(w1, mem);
					break;

				case 2:
					Ldrsh(w1, mem);
					break;

				case 4:
					Ldr(w1, mem);
					break;

				case 8:
					Ldr(x1, mem);
					break;

				default:
					die("Invalid size");
					break;
				}
				if (op.size == 8)
					Str(x1, sh4_context_mem_operand(op.rd._reg));
				else
					Str(w1, sh4_context_mem_operand(op.rd._reg));
			}
		}
		else
		{
			// Not RAM
			if (op.size == 8)
			{
				// Need to call the handler twice
				Mov(w0, addr);
				GenCallRuntime((void (*)())ptr);
				if (regalloc.IsAllocf(op.rd))
					Fmov(regalloc.MapVRegister(op.rd, 0), w0);
				else
					Str(w0, sh4_context_mem_operand(op.rd._reg));

				Mov(w0, addr + 4);
				GenCallRuntime((void (*)())ptr);
				if (regalloc.IsAllocf(op.rd))
					Fmov(regalloc.MapVRegister(op.rd, 1), w0);
				else
					Str(w0, sh4_context_mem_operand((Sh4RegType)(op.rd._reg + 1)));
			}
			else
			{
				Mov(w0, addr);

				switch(op.size)
				{
				case 1:
					GenCallRuntime((void (*)())ptr);
					Sxtb(w0, w0);
					break;

				case 2:
					GenCallRuntime((void (*)())ptr);
					Sxth(w0, w0);
					break;

				case 4:
					GenCallRuntime((void (*)())ptr);
					break;

				default:
					die("Invalid size");
					break;
				}

				if (regalloc.IsAllocg(op.rd))
					Mov(regalloc.MapRegister(op.rd), w0);
				else
				{
					verify(regalloc.IsAllocf(op.rd));
					Fmov(regalloc.MapVRegister(op.rd), w0);
				}
			}
		}

		return true;
	}

	// Fast accesses from/to the allocated registers, without padding.
	// 32-bit and less:			64-bit:
	//   ubfx x1, xA, #0, #29	  ubfx x1, xA, #0, #29
	//   ldr/str rD, [x27, x1]	  add x1, x27, x1
	//							  ldp/stp s1, s2, [x1]
	// If the access faults, rewriteDirect() turns it into:
	//   mov w0, wA				  mov w0, wA
	//   bl <stub>				  bl <stub>
	//							  nop
	bool GenReadMemoryDirect(const shil_opcode& op)
	{
		if (mmu_enabled() || !addrspace::virtmemEnabled())
			return false;
		if (op.size == 8)
		{
			if (!regalloc.IsAllocf(op.rd) || op.rd.count() != 2)
				return false;
		}
		else if (op.size == 4 ? !regalloc.IsAllocAny(op.rd) : !regalloc.IsAllocg(op.rd))
			return false;

		const Register& addr = GenMemAddr(op);
		// Without the region bits, unless the whole guest address space is mapped
		MemOperand mem(x27, x1);
		if (addrspace::fullSpace)
			mem = MemOperand(x27, addr, UXTW);
		else
			Ubfx(x1, addr.X(), 0, 29);
		switch (op.size)
		{
		case 1:
			Ldrsb(regalloc.MapRegister(op.rd), mem);
			break;
		case 2:
			Ldrsh(regalloc.MapRegister(op.rd), mem);
			break;
		case 4:
			if (regalloc.IsAllocf(op.rd))
				Ldr(regalloc.MapVRegister(op.rd), mem);
			else
				Ldr(regalloc.MapRegister(op.rd), mem);
			break;
		case 8:
			if (addrspace::fullSpace)
				Add(x1, x27, Operand(addr, UXTW));
			else
				Add(x1, x27, x1);
			Ldp(regalloc.MapVRegister(op.rd, 0), regalloc.MapVRegister(op.rd, 1), MemOperand(x1));
			break;
		default:
			die("Invalid size");
		}
		return true;
	}

	bool GenWriteMemoryDirect(const shil_opcode& op)
	{
		if (mmu_enabled() || !addrspace::virtmemEnabled())
			return false;
		if (op.size == 8)
		{
			if (!regalloc.IsAllocf(op.rs2) || op.rs2.count() != 2)
				return false;
		}
		else if (op.size == 4 ? !regalloc.IsAllocAny(op.rs2) : !regalloc.IsAllocg(op.rs2))
			return false;

		const Register& addr = GenMemAddr(op);
		// Without the region bits, unless the whole guest address space is mapped
		MemOperand mem(x27, x1);
		if (addrspace::fullSpace)
			mem = MemOperand(x27, addr, UXTW);
		else
			Ubfx(x1, addr.X(), 0, 29);
		switch (op.size)
		{
		case 1:
			Strb(regalloc.MapRegister(op.rs2), mem);
			break;
		case 2:
			Strh(regalloc.MapRegister(op.rs2), mem);
			break;
		case 4:
			if (regalloc.IsAllocf(op.rs2))
				Str(regalloc.MapVRegister(op.rs2), mem);
			else
				Str(regalloc.MapRegister(op.rs2), mem);
			break;
		case 8:
			if (addrspace::fullSpace)
				Add(x1, x27, Operand(addr, UXTW));
			else
				Add(x1, x27, x1);
			Stp(regalloc.MapVRegister(op.rs2, 0), regalloc.MapVRegister(op.rs2, 1), MemOperand(x1));
			break;
		default:
			die("Invalid size");
		}
		return true;
	}

	void GenDirectCall(int addrReg, DynaCode *stub, bool pair)
	{
		if (addrReg == 0)
			Nop();
		else
			Mov(w0, Register(addrReg, 32));
		GenCall(stub);
		if (pair)
			Nop();
	}

	bool GenReadMemoryFast(const shil_opcode& op, size_t opid)
	{
		// Direct memory access. Need to handle SIGSEGV and rewrite block as needed. See rewrite()
		if (!addrspace::virtmemEnabled())
			return false;

		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		// WARNING: the rewrite code relies on having 2 ops before the memory access
		// Update rewrite (and perhaps read_memory_rewrite_size) if adding or removing code
		Ubfx(x1, x0, 0, 29);
		Add(x1, x1, sizeof(Sh4Context), LeaveFlags);

		switch (op.size)
		{
		case 1:
			Ldrsb(w0, MemOperand(x28, x1));
			break;

		case 2:
			Ldrsh(w0, MemOperand(x28, x1));
			break;

		case 4:
			Ldr(w0, MemOperand(x28, x1));
			break;

		case 8:
			Ldr(x0, MemOperand(x28, x1));
			break;
		}
		EnsureCodeSize(start_instruction, read_memory_rewrite_size);

		return true;
	}

	void GenWriteMemory(const shil_opcode& op, size_t opid, bool optimise)
	{
		if (GenWriteMemoryImmediate(op))
			return;
		if (fastMmu())
		{
			GenMmuAccess(op);
			return;
		}

		if (optimise && GenWriteMemoryDirect(op))
			return;

		GenMemAddr(op, &w0);
		genMmuLookup(op, 1);

		if (op.size != 8)
			shil_param_to_host_reg(op.rs2, w1);
		else
			shil_param_to_host_reg(op.rs2, x1);
		if (optimise && GenWriteMemoryFast(op, opid))
			return;

		GenWriteMemorySlow(op.size);
	}

	bool GenWriteMemoryImmediate(const shil_opcode& op)
	{
		if (!op.rs1.is_imm())
			return false;

		void *ptr;
		bool isram;
		u32 addr;
		if (!rdv_writeMemImmediate(op.rs1._imm, op.size, ptr, isram, addr, block))
			return false;

		if (isram)
		{
			Register reg2;
			if (op.rs2.is_imm())
			{
				Mov(w1, op.rs2._imm);
				reg2 = w1;
			}
			else if (regalloc.IsAllocg(op.rs2))
			{
				reg2 = regalloc.MapRegister(op.rs2);
			}
			else if (op.size == 8)
			{
				shil_param_to_host_reg(op.rs2, x1);
				reg2 = x1;
			}
			else if (regalloc.IsAllocf(op.rs2))
			{
				Fmov(w1, regalloc.MapVRegister(op.rs2));
				reg2 = w1;
			}
			else
				die("Invalid rs2 param");

			const MemOperand mem = GenHostAddress(x0, ptr);
			switch (op.size)
			{
			case 1:
				Strb(reg2, mem);
				break;

			case 2:
				Strh(reg2, mem);
				break;

			case 4:
				Str(reg2, mem);
				break;

			case 8:
				Str(reg2, mem);
				break;

			default:
				die("Invalid size");
				break;
			}
		}
		else
		{
			// Not RAM
			Mov(w0, addr);
			shil_param_to_host_reg(op.rs2, x1);
			if (op.size == 8)
			{
				// Need to call the handler twice
				GenCallRuntime((void (*)())ptr);

				Mov(w0, addr + 4);
				shil_param_to_host_reg(op.rs2, x1);
				Lsr(x1, x1, 32);
				GenCallRuntime((void (*)())ptr);
			}
			else
			{
				if (op.size == 1)
					Uxtb(w1, w1);
				else if (op.size == 2)
					Uxth(w1, w1);
				GenCallRuntime((void (*)())ptr);
			}
		}

		return true;
	}

	bool GenWriteMemoryFast(const shil_opcode& op, size_t opid)
	{
		// Direct memory access. Need to handle SIGSEGV and rewrite block as needed. See rewrite()
		if (!addrspace::virtmemEnabled())
			return false;

		Instruction *start_instruction = GetCursorAddress<Instruction *>();

		// WARNING: the rewrite code relies on having 2 ops before the memory access
		// Update rewrite (and perhaps write_memory_rewrite_size) if adding or removing code
		Ubfx(x7, x0, 0, 29);
		Add(x7, x7, sizeof(Sh4Context), LeaveFlags);

		switch(op.size)
		{
		case 1:
			Strb(w1, MemOperand(x28, x7));
			break;

		case 2:
			Strh(w1, MemOperand(x28, x7));
			break;

		case 4:
			Str(w1, MemOperand(x28, x7));
			break;

		case 8:
			Str(x1, MemOperand(x28, x7));
			break;
		}
		EnsureCodeSize(start_instruction, write_memory_rewrite_size);

		return true;
	}

	void EnsureCodeSize(Instruction *start_instruction, int code_size)
	{
		while (GetCursorAddress<Instruction *>() - start_instruction < code_size * kInstructionSize)
			Nop();
		verify (GetCursorAddress<Instruction *>() - start_instruction == code_size * kInstructionSize);
	}

	void CheckBlock(bool force_checks, RuntimeBlockInfo* block)
	{
		if (mmu_enabled() && !fastMmu())
		{
			// Verify that pc == block->vaddr
			Mov(w0, block->vaddr);
			Mov(w1, block->addr);
			GenCall(checkBlockAddr);
		}

		if (force_checks)
		{
			// Verify that the block hasn't been modified
			Label blockcheck_fail;
			s32 sz = block->sh4_code_size;
			u8* ptr = GetMemPtr(block->addr, sz);
			if (ptr != NULL)
			{
				Ldr(x9, reinterpret_cast<uintptr_t>(ptr));

				while (sz > 0)
				{
					if (sz >= 8)
					{
						Ldr(x10, MemOperand(x9, 8, PostIndex));
						Ldr(x11, *(u64*)ptr);
						Cmp(x10, x11);
						sz -= 8;
						ptr += 8;
					}
					else if (sz >= 4)
					{
						Ldr(w10, MemOperand(x9, 4, PostIndex));
						Ldr(w11, *(u32*)ptr);
						Cmp(w10, w11);
						sz -= 4;
						ptr += 4;
					}
					else
					{
						Ldrh(w10, MemOperand(x9, 2, PostIndex));
						Mov(w11, *(u16*)ptr);
						Cmp(w10, w11);
						sz -= 2;
						ptr += 2;
					}
					B(ne, &blockcheck_fail);
				}
			}

			Label blockcheck_success;
			B(&blockcheck_success);
			Bind(&blockcheck_fail);
			if (fastMmu())
			{
				Mov(w0, block->vaddr);
				Str(w0, sh4_context_mem_operand(&sh4ctx.pc));
			}
			Mov(w0, block->addr);
			GenBranch(blockCheckFail);

			Bind(&blockcheck_success);
		}

		if (mmu_enabled() && block->has_fpu_op)
		{
			// Verify that the FPU is enabled
			if (fastMmu())
			{
				Label enabled;
				Ldr(w10, sh4_context_mem_operand(&sh4ctx.sr.status));
				Tbz(w10, 15, &enabled);
				Mov(w0, block->vaddr);
				GenBranch(checkBlockFpu);
				Bind(&enabled);
			}
			else
			{
				Mov(w0, block->vaddr);
				GenCall(checkBlockFpu);
			}
		}
	}

	void shil_param_to_host_reg(const shil_param& param, const Register& reg)
	{
		if (param.is_imm())
		{
			Mov(reg, param._imm);
		}
		else if (param.is_reg())
		{
			if (param.is_r64f() && !regalloc.IsAllocf(param))
			{
				Ldr(reg, sh4_context_mem_operand(param._reg));
			}
			else if (param.is_r32f() || param.is_r64f())
			{
				if (regalloc.IsAllocf(param))
					Fmov(reg.W(), regalloc.MapVRegister(param, 0));
				else
					Ldr(reg.W(), sh4_context_mem_operand(param._reg));
				if (param.is_r64f())
				{
					Fmov(w15, regalloc.MapVRegister(param, 1));
					Bfm(reg, x15, 32, 31);
				}
			}
			else
			{
				if (regalloc.IsAllocg(param))
					Mov(reg.W(), regalloc.MapRegister(param));
				else
					Ldr(reg.W(), sh4_context_mem_operand(param._reg));
			}
		}
		else
		{
			verify(param.is_null());
		}
	}

	void host_reg_to_shil_param(const shil_param& param, const CPURegister& reg)
	{
		if (reg.Is64Bits())
		{
			if (regalloc.IsAllocf(param))
			{
				verify(param.count() == 2);
				Fmov(regalloc.MapVRegister(param, 0), reg.W());
				Lsr(reg.X(), reg.X(), 32);
				Fmov(regalloc.MapVRegister(param, 1), reg.W());
			}
			else
			{
				Str((const Register&)reg, sh4_context_mem_operand(param._reg));
			}
		}
		else if (regalloc.IsAllocg(param))
		{
			if (reg.IsRegister())
				Mov(regalloc.MapRegister(param), (const Register&)reg);
			else
				Fmov(regalloc.MapRegister(param), (const VRegister&)reg);
		}
		else if (regalloc.IsAllocf(param))
		{
			if (reg.IsVRegister())
				Fmov(regalloc.MapVRegister(param), (const VRegister&)reg);
			else
				Fmov(regalloc.MapVRegister(param), (const Register&)reg);
		}
		else
		{
			Str(reg, sh4_context_mem_operand(param._reg));
		}
	}

	struct CC_PS
	{
		CanonicalParamType type;
		const shil_param *prm;
	};
	std::vector<CC_PS> CC_pars;
	std::vector<const WRegister*> call_regs;
	std::vector<const XRegister*> call_regs64;
	std::vector<const VRegister*> call_fregs;
	Arm64RegAlloc regalloc;
	RuntimeBlockInfo* block = NULL;
	const int read_memory_rewrite_size = 7;	// ubfx, add, ldr for fast access. calling a handler can use more than 3 depending on offset
	const int write_memory_rewrite_size = 7; // ubfx, add, str
	Sh4Context& sh4ctx;
	Sh4CodeBuffer& codeBuffer;
};

class Arm64Dynarec : public Sh4Dynarec
{
public:
	Arm64Dynarec() {
		sh4Dynarec = this;
	}

	void init(Sh4Context& sh4ctx, Sh4CodeBuffer& codeBuffer) override
	{
		INFO_LOG(DYNAREC, "Initializing the ARM64 dynarec");
		this->sh4ctx = &sh4ctx;
		this->codeBuffer = &codeBuffer;
	}

	void reset() override
	{
		unwinder.clear();
		::mainloop = nullptr;

		if (sh4ctx->CpuRunning)
		{
			// Force the dynarec out of mainloop() to regenerate it
			sh4ctx->CpuRunning = 0;
			restarting = true;
		}
		else
			generate_mainloop();
	}

	void mainloop(void* v_cntx) override
	{
		try {
			do {
				restarting = false;
				generate_mainloop();

				::mainloop(v_cntx);
				if (restarting && !emu.restartCpu())
					restarting = false;
			} while (restarting);
		} catch (const SH4ThrownException&) {
			ERROR_LOG(DYNAREC, "SH4ThrownException in mainloop");
			throw FlycastException("Fatal: Unhandled SH4 exception");
		}
	}

	void compile(RuntimeBlockInfo* block, bool smc_checks, bool optimise) override
	{
		verify(codeBuffer->getFreeSpace() >= 16 * 1024);

		compiler = new Arm64Assembler(*sh4ctx, *codeBuffer);

		compiler->compileBlock(block, smc_checks, optimise);

		delete compiler;
		compiler = nullptr;
	}

	void canonStart(const shil_opcode *op) override
	{
		compiler->canonStart(op);
	}

	void canonParam(const shil_opcode *op, const shil_param *par, CanonicalParamType tp) override
	{
		compiler->canonParam(*op, par, tp);
	}

	void canonCall(const shil_opcode *op, void *function) override
	{
		compiler->canonCall(op, function);
	}

	void canonFinish(const shil_opcode *op) override {
	}

	void generate_mainloop()
	{
		if (::mainloop != nullptr)
			return;
		jitWriteProtect(*codeBuffer, false);
		compiler = new Arm64Assembler(*sh4ctx, *codeBuffer);

		compiler->GenMainloop();

		delete compiler;
		compiler = nullptr;
		jitWriteProtect(*codeBuffer, true);
	}

	RuntimeBlockInfo* allocateBlock() override
	{
		generate_mainloop();
		return new DynaRBI(*sh4ctx, *codeBuffer);
	}

	void handleException(host_context_t &context) override
	{
		context.pc = (uintptr_t)::handleException;
	}

	bool rewrite(host_context_t &context, void *faultAddress) override
	{
		constexpr u32 STR_LDR_MASK = 0xFFE0EC00;

		static const u32 armv8_mem_ops[] = {
				0x38E06800,		// Ldrsb
				0x78E06800,		// Ldrsh
				0xB8606800,		// Ldr w
				0xF8606800,		// Ldr x
				0x38206800,		// Strb
				0x78206800,		// Strh
				0xB8206800,		// Str w
				0xF8206800,		// Str x
		};
		static const bool read_ops[] = {
				true,
				true,
				true,
				true,
				false,
				false,
				false,
				false,
		};
		static const u32 op_sizes[] = {
				1,
				2,
				4,
				8,
				1,
				2,
				4,
				8,
		};

		if (codeBuffer == nullptr)
			// init() not called yet
			return false;
		//LOGI("Sh4Dynarec::rewrite pc %zx\n", context.pc);
		u32 *code_ptr = (u32 *)CC_RX2RW(context.pc);
		if ((u8 *)code_ptr < (u8 *)codeBuffer->getBase()
				|| (u8 *)code_ptr >= (u8 *)codeBuffer->getBase() + codeBuffer->getSize())
			return false;
		jitWriteProtect(*codeBuffer, false);
		u32 armv8_op = *code_ptr;
		if (fastMmu() ? rewriteMmu(context, code_ptr, armv8_op, faultAddress) : rewriteDirect(context, code_ptr, armv8_op))
		{
			jitWriteProtect(*codeBuffer, true);
			return true;
		}
		bool is_read = false;
		u32 size = 0;
		bool found = false;
		u32 masked = armv8_op & STR_LDR_MASK;
		for (u32 i = 0; i < std::size(armv8_mem_ops); i++)
		{
			if (masked == armv8_mem_ops[i])
			{
				size = op_sizes[i];
				is_read = read_ops[i];
				found = true;
				break;
			}
		}
		verify(found);

		// Skip the preceding ops (add, ubfx)
		u32 *code_rewrite = code_ptr - 2;
		Arm64Assembler *assembler = new Arm64Assembler(*sh4ctx, *codeBuffer, code_rewrite);
		if (is_read)
			assembler->GenReadMemorySlow(size);
		else if (!is_read && size >= 4 && (context.x[0] >> 26) == 0x38)
			assembler->GenWriteStoreQueue(size);
		else
			assembler->GenWriteMemorySlow(size);
		assembler->Finalize(true);
		delete assembler;
		context.pc = (uintptr_t)CC_RW2RX(code_rewrite);
		jitWriteProtect(*codeBuffer, true);

		return true;
	}

	bool rewriteTrackedWrite(host_context_t &context) override
	{
		if (codeBuffer == nullptr || mmu_enabled() || !addrspace::fullSpace)
			return false;
		u32 *code_ptr = (u32 *)CC_RX2RW(context.pc);
		if ((u8 *)code_ptr < (u8 *)codeBuffer->getBase()
				|| (u8 *)code_ptr >= (u8 *)codeBuffer->getBase() + codeBuffer->getSize())
			return false;
		const u32 op = *code_ptr;
		// str rV, [x27, wA, uxtw]	or for a known address
		// str rV, [x27, x0]
		const int addrReg = (op >> 16) & 31;
		if ((op & 0xFFE0) != 0x4B60 && ((op & 0xFFE0) != 0x6B60 || addrReg != 0))
			return false;
		const int addr = addrReg == 0 ? 0 : addrReg - FIRST_GREG + 1;
		if (addr < 0 || addr > STUB_GREGS)
			return false;
		const int rt = op & 31;
		int value = rt == 1 ? STUB_GREGS : rt - FIRST_GREG;
		DynaCode *stub;
		if ((op & 0xFFE00000) == 0xBC200000)
		{
			value = rt - FIRST_FREG;
			if (value < 0 || value >= STUB_FREGS)
				return false;
			stub = trackedStubF[addr][value];
		}
		else
		{
			if (value < 0 || value > STUB_GREGS)
				return false;
			switch (op & 0xFFE00000)
			{
			case 0x38200000: stub = trackedStub[0][addr][value]; break;
			case 0x78200000: stub = trackedStub[1][addr][value]; break;
			case 0xB8200000: stub = trackedStub[2][addr][value]; break;
			default: return false;
			}
		}
		jitWriteProtect(*codeBuffer, false);
		{
			Arm64Assembler assembler(*sh4ctx, *codeBuffer, code_ptr);
			assembler.GenCall(stub);
			assembler.Finalize(true);
		}
		jitWriteProtect(*codeBuffer, true);
		context.pc = (uintptr_t)CC_RW2RX(code_ptr);
		return true;
	}

private:
	// Rewrite the accesses generated by GenMmuAccess()
	bool rewriteMmu(host_context_t &context, u32 *code_ptr, u32 armv8_op, void *faultAddress)
	{
		u32 view, vaddr;
		if (!addrspace::getViewAddress(faultAddress, view, vaddr))
			return false;
		if (addrspace::getViewPhys(view)[vaddr >> 12] == 0)
		{
			mmuFaultPc = context.pc;
			mmuFaultAddress = vaddr;
			context.pc = (uintptr_t)CC_RW2RX(mmuFaultStub);
			return true;
		}
		// Not memory, or read only
		if ((armv8_op & 0x0020FFE0) == 0x00204B60)
			// ldr/str rV, [x27, wA, uxtw]
			return rewriteMmuSingle(context, code_ptr, armv8_op);
		const int page = (armv8_op >> 5) & 31;
		if ((armv8_op & 0xFFBF8000) != 0x2D000000)
			return false;
		// add xP, x27, wA, uxtw
		// ldp/stp s1, s2, [xP]
		if ((code_ptr[-1] & 0xFFE0FFFF) != (0x8B204000u | (27 << 5) | page))
			return false;
		const int r1 = (int)(armv8_op & 31) - FIRST_FREG;
		const int r2 = (int)((armv8_op >> 10) & 31) - FIRST_FREG;
		if (r1 < 0 || r1 >= STUB_FREGS || r2 < 0 || r2 >= STUB_FREGS || r1 == r2)
			return false;
		Arm64Assembler assembler(*sh4ctx, *codeBuffer, code_ptr - 1);
		assembler.Mov(w12, Register((code_ptr[-1] >> 16) & 31, 32));
		assembler.GenCall((armv8_op & 0x00400000) ? mmuReadStub64[r1][r2] : mmuWriteStub64[r1][r2]);
		assembler.Finalize(true);
		context.pc = (uintptr_t)CC_RW2RX(code_ptr - 1);
		return true;
	}

	bool rewriteMmuSingle(host_context_t &context, u32 *code_ptr, u32 armv8_op)
	{
		int access;
		bool isFloat = false;
		switch (armv8_op & 0xFFE00000)
		{
		case 0x38E00000: access = DA_Read8; break;		// ldrsb w
		case 0x78E00000: access = DA_Read16; break;		// ldrsh w
		case 0xB8600000: access = DA_Read32; break;		// ldr w
		case 0xBC600000: access = DA_ReadF; isFloat = true; break;	// ldr s
		case 0x38200000: access = DA_Write8; break;		// strb
		case 0x78200000: access = DA_Write16; break;	// strh
		case 0xB8200000: access = DA_Write32; break;	// str w
		case 0xBC200000: access = DA_WriteF; isFloat = true; break;	// str s
		case 0xF8600000: access = DA_Read64; break;		// ldr x2
		case 0xF8200000: access = DA_Write64; break;	// str x2
		default: return false;
		}
		const int rt = armv8_op & 31;
		const int value = isFloat ? rt - FIRST_FREG : rt == 2 ? STUB_GREGS : rt - FIRST_GREG;
		const int addrReg = (armv8_op >> 16) & 31;
		const int addr = addrReg == 0 ? 0 : addrReg >= 5 && addrReg <= 7 ? addrReg - 4 : addrReg - FIRST_GREG + 4;
		if (value < 0 || value > STUB_GREGS || addr < 0 || addr >= MMU_ADDRS || mmuStub[access][addr][value] == nullptr)
			return false;
		Arm64Assembler assembler(*sh4ctx, *codeBuffer, code_ptr);
		assembler.GenCall(mmuStub[access][addr][value]);
		assembler.Finalize(true);
		context.pc = (uintptr_t)CC_RW2RX(code_ptr);
		return true;
	}

	// Rewrite "ldr/str rV, [x27, wA, uxtw]" to "bl <stub>"
	bool rewriteFullSpace(host_context_t &context, u32 *code_ptr, u32 armv8_op)
	{
		int access;
		bool isFloat = false;
		switch (armv8_op & 0xFFE00000)
		{
		case 0x38E00000: access = DA_Read8; break;		// ldrsb w
		case 0x78E00000: access = DA_Read16; break;		// ldrsh w
		case 0xB8600000: access = DA_Read32; break;		// ldr w
		case 0xBC600000: access = DA_ReadF; isFloat = true; break;	// ldr s
		case 0x38200000: access = DA_Write8; break;		// strb
		case 0x78200000: access = DA_Write16; break;	// strh
		case 0xB8200000: access = DA_Write32; break;	// str w
		case 0xBC200000: access = DA_WriteF; isFloat = true; break;	// str s
		default: return false;
		}
		const int value = (int)(armv8_op & 31) - (isFloat ? FIRST_FREG : FIRST_GREG);
		const int addrReg = (armv8_op >> 16) & 31;
		const int addr = addrReg == 0 ? 0 : addrReg - FIRST_GREG + 1;
		if (value < 0 || value >= STUB_GREGS || addr < 0 || addr > STUB_GREGS)
			return false;
		if (((u32)context.x[addrReg] >> 26) == 0x38)
		{
			if (access == DA_Write32)
				access = DA_Sq;
			else if (access == DA_WriteF)
				access = DA_SqF;
		}
		Arm64Assembler assembler(*sh4ctx, *codeBuffer, code_ptr);
		assembler.GenCall(directStub[access][addr][value]);
		assembler.Finalize(true);
		context.pc = (uintptr_t)CC_RW2RX(code_ptr);
		return true;
	}

	// Rewrite the accesses generated by GenReadMemoryDirect() and GenWriteMemoryDirect()
	bool rewriteDirect(host_context_t &context, u32 *code_ptr, u32 armv8_op)
	{
		const int rt = armv8_op & 31;
		DynaCode *stub = nullptr;
		if (addrspace::fullSpace && (armv8_op & 0x0020FFE0) == 0x00204B60)
			return rewriteFullSpace(context, code_ptr, armv8_op);
		bool pair = false;
		bool write32 = false;
		DynaCode *storeQueueStub = nullptr;

		if ((armv8_op & 0xFFBF83E0) == 0x2D000020)
		{
			// ldp/stp s1, s2, [x1]
			const int r1 = rt - FIRST_FREG;
			const int r2 = ((armv8_op >> 10) & 31) - FIRST_FREG;
			if (r1 < 0 || r1 >= STUB_FREGS || r2 < 0 || r2 >= STUB_FREGS || r1 == r2)
				return false;
			pair = true;
			if (armv8_op & 0x00400000)
				stub = readStub64[r1][r2];
			else
			{
				stub = writeStub64[r1][r2];
				storeQueueStub = sqStub64[r1][r2];
				write32 = true;
			}
		}
		else
		{
			// Rn = x27, Rm = x1, no shift
			constexpr u32 OPERANDS = 0x00016B60;
			if ((armv8_op & 0x001FFFE0) != OPERANDS)
				return false;
			const int greg = rt - FIRST_GREG;
			const int freg = rt - FIRST_FREG;
			const bool gvalid = greg >= 0 && greg < STUB_GREGS;
			const bool fvalid = freg >= 0 && freg < STUB_FREGS;
			switch (armv8_op & 0xFFE00000)
			{
			case 0x38E00000:	// ldrsb w
				if (gvalid) stub = readStub[0][greg];
				break;
			case 0x78E00000:	// ldrsh w
				if (gvalid) stub = readStub[1][greg];
				break;
			case 0xB8600000:	// ldr w
				if (gvalid) stub = readStub[2][greg];
				break;
			case 0xBC600000:	// ldr s
				if (fvalid) stub = readStubF[freg];
				break;
			case 0x38200000:	// strb
				if (gvalid) stub = writeStub[0][greg];
				break;
			case 0x78200000:	// strh
				if (gvalid) stub = writeStub[1][greg];
				break;
			case 0xB8200000:	// str w
				if (gvalid)
				{
					stub = writeStub[2][greg];
					storeQueueStub = sqStub[greg];
					write32 = true;
				}
				break;
			case 0xBC200000:	// str s
				if (fvalid)
				{
					stub = writeStubF[freg];
					storeQueueStub = sqStubF[freg];
					write32 = true;
				}
				break;
			}
		}
		if (stub == nullptr)
			return false;

		u32 *code_rewrite = code_ptr - (pair ? 2 : 1);
		int addrReg;
		if (addrspace::fullSpace)
		{
			if (!pair)
				return false;
			// add x1, x27, wA, uxtw
			code_rewrite++;
			verify((*code_rewrite & 0xFFE0FFFF) == 0x8B204361);
			addrReg = (*code_rewrite >> 16) & 31;
		}
		else
		{
			// ubfx x1, xA, #0, #29
			verify((*code_rewrite & 0xFFFFFC1F) == 0xD3407001);
			addrReg = (*code_rewrite >> 5) & 31;
		}
		if (write32 && ((u32)context.x[addrReg] >> 26) == 0x38)
			stub = storeQueueStub;

		Arm64Assembler assembler(*sh4ctx, *codeBuffer, code_rewrite);
		assembler.GenDirectCall(addrReg, stub, pair && !addrspace::fullSpace);
		assembler.Finalize(true);
		context.pc = (uintptr_t)CC_RW2RX(code_rewrite);

		return true;
	}

	Arm64Assembler* compiler = nullptr;
	bool restarting = false;
	Sh4Context *sh4ctx = nullptr;
	Sh4CodeBuffer *codeBuffer = nullptr;
};

static Arm64Dynarec instance;

u32 DynaRBI::Relink()
{
#ifndef NO_BLOCK_LINKING
	//printf("DynaRBI::Relink %08x\n", this->addr);
	jitWriteProtect(codeBuffer, false);
	Arm64Assembler *compiler = new Arm64Assembler(sh4ctx, codeBuffer, (u8 *)this->code + this->relink_offset);

	u32 code_size = compiler->RelinkBlock(this);
	compiler->Finalize(true);
	delete compiler;
	jitWriteProtect(codeBuffer, true);

	return code_size;
#else
	return 0;
#endif
}

void Arm64RegAlloc::Preload(u32 reg, eReg nreg)
{
	assembler->Ldr(Register(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Writeback(u32 reg, eReg nreg)
{
	if (reg == reg_pc_dyn && (!mmu_enabled() || fastMmu()))
		// Only used at the end of the block, from w29
		return;
	assembler->Str(Register(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Preload_FPU(u32 reg, eFReg nreg)
{
	assembler->Ldr(VRegister(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
void Arm64RegAlloc::Writeback_FPU(u32 reg, eFReg nreg)
{
	assembler->Str(VRegister(nreg, 32), assembler->sh4_context_mem_operand((Sh4RegType)reg));
}
#endif	// FEAT_SHREC == DYNAREC_JIT
