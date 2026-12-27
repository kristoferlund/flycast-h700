/*
	Instruction scheduler for in-order cores (Cortex-A53, A55, A35).

	The code generator emits each guest operation as load / compute / store, so most instructions wait for the one
	just before. This pass reorders the host code of a block to fill these holes. It only permutes instructions between
	two barriers: branches, branch targets, calls and any instruction it doesn't know.

	An access to guest memory through x27 may later be replaced by a call to a memory handler. So:
	- guest accesses always stay in order
	- they are considered to overwrite the scratch registers and the flags
	- they aren't reordered with accesses to the part of the SH4 context that a handler may use
*/
#pragma once
#include "types.h"
#include <algorithm>
#include <vector>

class Arm64Scheduler
{
public:
	// guestStateStart, guestStateEnd: range of offsets from x28 that memory handlers don't use
	// cyclesReg: register that must be up to date when a memory handler is called
	Arm64Scheduler(u32 guestStateStart, u32 guestStateEnd, u32 cyclesReg)
		: stateStart(guestStateStart), stateEnd(guestStateEnd), handlerReads(gpr(cyclesReg)) {}

	// An access to guest memory when the mmu is on:
	//   cbz xP, <miss>
	//   ldr/str rV, [xP, wA, uxtw]		or	add xP, xP, wA, uxtw; ldp/stp s1, s2, [xP]
	// The code at <miss> returns after the cbz. It keeps the registers in mmuKept.
	struct MmuAccess
	{
		u32 index;		// position of the cbz, updated by run()
		u32 length;
		u64 unsaved;	// allocated registers that <miss> writes to the context
	};
	static constexpr u64 MmuKept = 0xEE7;	// x0-x2, x5-x7, x9-x11

	static u64 regMask(u32 reg, bool isFloat) {
		return isFloat ? fpr(reg) : gpr(reg);
	}

	void run(u32 *start, u32 *end, std::vector<MmuAccess>& accesses)
	{
		mmuAccesses = &accesses;
		codeStart = start;
		newIndices.clear();
		run(start, end);
		for (const auto& [access, index] : newIndices)
			accesses[access].index = index;
		mmuAccesses = nullptr;
	}

	// Reorder the instructions in [start, end)
	void run(u32 *start, u32 *end)
	{
		const size_t count = end - start;
		std::vector<bool> target(count + 1);
		for (size_t i = 0; i < count; i++)
		{
			s32 offset;
			if (branchOffset(start[i], offset))
			{
				const ptrdiff_t dest = (ptrdiff_t)i + offset;
				if (dest >= 0 && dest <= (ptrdiff_t)count)
					target[dest] = true;
			}
		}
		nodes.clear();
		u32 *segment = start;
		for (size_t i = 0; i < count; )
		{
			if (target[i] || nodes.size() == MaxNodes)
			{
				schedule(segment);
				segment = start + i;
			}
			if (i + 2 < count && isPositionalAccess(start[i + 2]))
			{
				// Arm64Dynarec::rewrite() replaces the access and the 2 instructions before
				schedule(segment);
				i += 3;
				segment = start + i;
				continue;
			}
			Node node;
			if (mmuAccesses != nullptr)
			{
				const int access = findMmuAccess(i);
				if (access >= 0)
				{
					decodeMmuAccess(start + i, access, node);
					node.reads |= handlerReads;
					nodes.push_back(node);
					i += node.length;
					continue;
				}
				if ((start[i] & 0xFFE0FC00) == 0xF8607800 && ((start[i] >> 5) & 31) == 27)
				{
					// ldr xP, [x27, xN, lsl #3]
					node.code[0] = start[i];
					node.unit = Memory;
					node.address = node.reads = gpr((start[i] >> 16) & 31) | gpr(27);
					node.writes = gpr(start[i] & 31);
					node.latency = 3;
					nodes.push_back(node);
					i++;
					continue;
				}
			}
			if (i + 1 < count && !target[i + 1] && decodeGuestPair(start + i, node))
			{
				node.reads |= handlerReads;
				nodes.push_back(node);
				i += 2;
			}
			else if (decode(start[i], node))
			{
				if (node.clobbers != 0)
					node.reads |= handlerReads;
				nodes.push_back(node);
				i++;
			}
			else
			{
				schedule(segment);
				i++;
				segment = start + i;
			}
		}
		schedule(segment);
	}

private:
	enum MemType { None, Context, Guest, Other };
	enum Unit { Alu, Memory, Float };

	static constexpr size_t MaxNodes = 64;
	static constexpr u64 Scratch = 0x4007FFFFull | (0xFFFF00FFull << 32);	// x0-x18, x30, v0-v7, v16-v31

	struct Node
	{
		u32 code[3] {};
		int mmuAccess = -1;
		u8 length = 1;
		Unit unit = Alu;
		MemType mem = None;
		bool store = false;
		bool readsFlags = false;
		bool writesFlags = false;
		u8 latency = 1;
		u32 offset = 0;
		u32 size = 0;
		u64 reads = 0;		// all the registers read
		u64 address = 0;	// registers read to compute an address
		u64 writes = 0;		// results
		u64 clobbers = 0;	// overwritten if replaced by a call

		// scheduling state
		int priority = 0;
		int ready = 0;
		int predecessors = 0;
	};

	static u64 gpr(u32 reg) {
		return reg == 31 ? 0 : 1ull << reg;
	}
	static u64 fpr(u32 reg) {
		return 1ull << (reg + 32);
	}

	static s32 signExtend(u32 v, int bits) {
		return (s32)(v << (32 - bits)) >> (32 - bits);
	}

	// Offset in instructions
	static bool branchOffset(u32 c, s32& offset)
	{
		if ((c & 0x7C000000) == 0x14000000)			// b, bl
			offset = signExtend(c & 0x03FFFFFF, 26);
		else if ((c & 0xFE000000) == 0x54000000		// b.cond
				|| (c & 0x7E000000) == 0x34000000)	// cbz, cbnz
			offset = signExtend((c >> 5) & 0x7FFFF, 19);
		else if ((c & 0x7E000000) == 0x36000000)	// tbz, tbnz
			offset = signExtend((c >> 5) & 0x3FFF, 14);
		else
			return false;
		return true;
	}

	// ldr/str rt, [x28, xN]
	static bool isPositionalAccess(u32 c) {
		return (c & 0x3B200FE0) == (0x38200800 | (28 << 5));
	}

	// add x1, x27, wN, uxtw
	// ldp/stp s1, s2, [x1]
	static bool decodeGuestPair(const u32 *code, Node& n)
	{
		if ((code[0] & 0xFFE0FFFF) != 0x8B204361 || (code[1] & 0xFFBF83E0) != 0x2D000020)
			return false;
		n.code[0] = code[0];
		n.code[1] = code[1];
		n.length = 2;
		n.unit = Memory;
		n.mem = Guest;
		n.address = gpr((code[0] >> 16) & 31);
		n.reads = n.address;
		n.store = (code[1] & 0x00400000) == 0;
		const u64 data = fpr(code[1] & 31) | fpr((code[1] >> 10) & 31);
		(n.store ? n.reads : n.writes) |= data;
		n.latency = 5;
		n.clobbers = Scratch;
		n.writesFlags = true;
		return true;
	}

	int findMmuAccess(size_t index) const
	{
		for (size_t i = 0; i < mmuAccesses->size(); i++)
			if ((*mmuAccesses)[i].index == index)
				return (int)i;
		return -1;
	}

	void decodeMmuAccess(const u32 *code, int index, Node& n) const
	{
		const MmuAccess& access = (*mmuAccesses)[index];
		n.mmuAccess = index;
		n.length = (u8)access.length;
		for (u32 i = 0; i < access.length; i++)
			n.code[i] = code[i];
		n.unit = Memory;
		n.mem = Guest;
		const u32 page = code[0] & 31;
		const u32 op = code[access.length - 1];
		n.address = gpr(page) | gpr((code[1] >> 16) & 31);
		n.reads = n.address | access.unsaved;
		u64 data;
		if (access.length == 3)
		{
			n.store = (op & 0x00400000) == 0;
			data = fpr(op & 31) | fpr((op >> 10) & 31);
			n.latency = 5;
			n.clobbers = gpr(page);
		}
		else
		{
			const bool vector = (op >> 26) & 1;
			n.store = ((op >> 22) & 3) == 0;
			data = vector ? fpr(op & 31) : gpr(op & 31);
			n.latency = vector ? 4 : 3;
		}
		(n.store ? n.reads : n.writes) |= data;
		n.clobbers |= Scratch & ~MmuKept;
		n.writesFlags = true;
	}

	// Returns false if unknown
	static bool decode(u32 c, Node& n)
	{
		n.code[0] = c;
		const u32 rd = c & 31;
		const u32 rn = (c >> 5) & 31;
		const u32 rm = (c >> 16) & 31;
		const u32 ra = (c >> 10) & 31;

		// Data processing, immediate
		if ((c & 0x1F000000) == 0x11000000)		// add, sub
		{
			n.writesFlags = (c >> 29) & 1;
			if (rn == 31 || (rd == 31 && !n.writesFlags))
				return false;	// sp
			n.reads = gpr(rn);
			n.writes = gpr(rd);
			return true;
		}
		if ((c & 0x1F800000) == 0x12000000)		// and, orr, eor, ands
		{
			n.writesFlags = ((c >> 29) & 3) == 3;
			if (rd == 31 && !n.writesFlags)
				return false;	// sp
			n.reads = gpr(rn);
			n.writes = gpr(rd);
			return true;
		}
		if ((c & 0x1F800000) == 0x12800000)		// movz, movn, movk
		{
			if (((c >> 29) & 3) == 3)
				n.reads = gpr(rd);
			n.writes = gpr(rd);
			return true;
		}
		if ((c & 0x1F800000) == 0x13000000)		// bitfield
		{
			n.reads = gpr(rn);
			if (((c >> 29) & 3) == 1)
				n.reads |= gpr(rd);
			n.writes = gpr(rd);
			n.latency = 2;
			return true;
		}
		if ((c & 0x1F800000) == 0x13800000)		// extr
		{
			n.reads = gpr(rn) | gpr(rm);
			n.writes = gpr(rd);
			n.latency = 2;
			return true;
		}
		// Data processing, registers
		if ((c & 0x1F000000) == 0x0A000000)		// logical, shifted register
		{
			n.writesFlags = ((c >> 29) & 3) == 3;
			n.reads = gpr(rn) | gpr(rm);
			n.writes = gpr(rd);
			n.latency = ra == 0 ? 1 : 2;
			return true;
		}
		if ((c & 0x1F200000) == 0x0B000000)		// add, sub, shifted register
		{
			n.writesFlags = (c >> 29) & 1;
			n.reads = gpr(rn) | gpr(rm);
			n.writes = gpr(rd);
			n.latency = ra == 0 ? 1 : 2;
			return true;
		}
		if ((c & 0x1FE00000) == 0x1A000000)		// adc, sbc
		{
			n.readsFlags = true;
			n.writesFlags = (c >> 29) & 1;
			n.reads = gpr(rn) | gpr(rm);
			n.writes = gpr(rd);
			return true;
		}
		if ((c & 0x3FE00000) == 0x1A800000)		// csel, csinc, csinv, csneg
		{
			n.readsFlags = true;
			n.reads = gpr(rn) | gpr(rm);
			n.writes = gpr(rd);
			return true;
		}
		if ((c & 0x7FE00000) == 0x1AC00000)		// shifts, div
		{
			n.reads = gpr(rn) | gpr(rm);
			n.writes = gpr(rd);
			n.latency = (c & 0xFC00) <= 0x0C00 ? 8 : 2;
			return true;
		}
		if ((c & 0x7FFF0000) == 0x5AC00000)		// rev, clz...
		{
			n.reads = gpr(rn);
			n.writes = gpr(rd);
			n.latency = 2;
			return true;
		}
		if ((c & 0x7F000000) == 0x1B000000)		// mul
		{
			n.reads = gpr(rn) | gpr(rm) | gpr(ra);
			n.writes = gpr(rd);
			n.latency = 4;
			return true;
		}
		// Loads and stores
		if ((c & 0x3A000000) == 0x38000000 || (c & 0x3B800000) == 0x29000000)
			return decodeMemory(c, n);
		// Scalar floating point
		if ((c & 0x5F200000) == 0x1E200000)
			return decodeFloat(c, n);
		if ((c & 0x5F000000) == 0x1F000000)		// fmadd...
		{
			n.unit = Float;
			n.reads = fpr(rn) | fpr(rm) | fpr(ra);
			n.writes = fpr(rd);
			n.latency = 8;
			return true;
		}
		// Vectors. rd is an input too, except for a few common ones.
		if ((c & 0x9F200400) == 0x0E200400)		// three same
		{
			n.unit = Float;
			n.reads = fpr(rn) | fpr(rm) | fpr(rd);
			n.writes = fpr(rd);
			n.latency = 5;
			return true;
		}
		if ((c & 0x9F3E0C00) == 0x0E200800)		// two registers misc.
		{
			n.unit = Float;
			n.reads = fpr(rn);
			if ((c & 0x2001F000) != 0x00017000)	// not fcvtl
				n.reads |= fpr(rd);
			n.writes = fpr(rd);
			n.latency = 5;
			return true;
		}
		if ((c & 0x9F000400) == 0x0F000000)		// by element
		{
			n.unit = Float;
			n.reads = fpr(rn) | fpr(rm);
			if ((c & 0x2000F000) != 0x00009000)	// not fmul
				n.reads |= fpr(rd);
			n.writes = fpr(rd);
			n.latency = (c & 0x2000F000) == 0x00009000 ? 5 : 8;
			return true;
		}
		return false;
	}

	static bool decodeMemory(u32 c, Node& n)
	{
		const u32 rt = c & 31;
		const u32 rn = (c >> 5) & 31;
		const bool vector = (c >> 26) & 1;
		n.unit = Memory;
		n.address = gpr(rn);
		if (rn == 31)
			return false;	// sp

		if ((c & 0x3B800000) == 0x29000000)		// ldp, stp, signed offset
		{
			const u32 opc = c >> 30;
			if (opc == 3 || (!vector && opc == 1))
				return false;
			const u32 size = vector ? 4u << opc : opc == 0 ? 4 : 8;
			const u32 rt2 = (c >> 10) & 31;
			n.store = ((c >> 22) & 1) == 0;
			const u64 data = vector ? fpr(rt) | fpr(rt2) : gpr(rt) | gpr(rt2);
			(n.store ? n.reads : n.writes) |= data;
			n.reads |= n.address;
			n.latency = 4;
			n.size = size * 2;
			const s32 offset = signExtend((c >> 15) & 0x7F, 7) * (s32)size;
			n.mem = rn == 28 && offset >= 0 ? Context : Other;
			n.offset = offset;
			return true;
		}
		const u32 opc = (c >> 22) & 3;
		u32 scale = c >> 30;
		if (vector)
		{
			if (opc >= 2)
			{
				if (scale != 0)
					return false;
				scale = 4;
			}
			n.store = (opc & 1) == 0;
		}
		else
		{
			if (scale == 3 && opc >= 2)
				return false;	// prfm
			n.store = opc == 0;
		}
		n.size = 1u << scale;
		n.latency = vector ? 4 : 3;
		const u64 data = vector ? fpr(rt) : gpr(rt);
		if ((c & 0x3B000000) == 0x39000000)		// unsigned offset
		{
			n.offset = ((c >> 10) & 0xFFF) << scale;
			n.mem = rn == 28 ? Context : Other;
		}
		else if ((c & 0x3B200C00) == 0x38200800)	// register offset
		{
			if (rn != 27)
				return false;
			n.address |= gpr((c >> 16) & 31);
			n.mem = Guest;
			if ((c & 0xF000) == 0x4000 || n.store)	// may be replaced by a call
			{
				n.clobbers = Scratch;
				n.writesFlags = true;
			}
		}
		else
			return false;
		(n.store ? n.reads : n.writes) |= data;
		n.reads |= n.address;
		return true;
	}

	static bool decodeFloat(u32 c, Node& n)
	{
		const u32 rd = c & 31;
		const u32 rn = (c >> 5) & 31;
		const u32 rm = (c >> 16) & 31;
		n.unit = Float;
		n.latency = 4;
		if (((c >> 22) & 3) >= 2)
			return false;
		switch ((c >> 10) & 3)
		{
		case 0:
			if (((c >> 10) & 0x3F) == 0)
			{
				const u32 opcode = (c >> 16) & 7;
				if (opcode == 2 || opcode == 3 || opcode == 7)	// scvtf, ucvtf, fmov
				{
					n.reads = gpr(rn);
					n.writes = fpr(rd);
				}
				else
				{
					n.reads = fpr(rn);
					n.writes = gpr(rd);
				}
				return true;
			}
			if ((c >> 31) != 0)
				return false;
			if (((c >> 10) & 0x1F) == 0x10)			// fmov, fabs, fneg, fsqrt, fcvt...
			{
				const u32 opcode = (c >> 15) & 0x3F;
				n.reads = fpr(rn);
				n.writes = fpr(rd);
				n.latency = opcode == 3 ? 17 : opcode < 3 ? 2 : 4;
				return true;
			}
			if (((c >> 10) & 0xF) == 8)				// fcmp
			{
				n.reads = fpr(rn);
				if ((c & 8) == 0)
					n.reads |= fpr(rm);
				n.writesFlags = true;
				return true;
			}
			if (((c >> 10) & 7) == 4)				// fmov imm
			{
				n.writes = fpr(rd);
				n.latency = 2;
				return true;
			}
			return false;
		case 2:
			n.reads = fpr(rn) | fpr(rm);
			n.writes = fpr(rd);
			if (((c >> 12) & 0xF) == 1)
				n.latency = ((c >> 22) & 3) == 0 ? 13 : 22;	// fdiv
			return true;
		case 3:										// fcsel
			n.reads = fpr(rn) | fpr(rm);
			n.writes = fpr(rd);
			n.readsFlags = true;
			n.latency = 2;
			return true;
		default:
			return false;
		}
	}

	bool memoryConflict(const Node& a, const Node& b) const
	{
		if (a.mem == None || b.mem == None)
			return false;
		if (a.mem == Guest && b.mem == Guest)
			return true;
		if (a.mem == Context && b.mem == Context)
			return (a.store || b.store) && a.offset < b.offset + b.size && b.offset < a.offset + a.size;
		if (mmuAccesses != nullptr && ((a.mem == Guest && b.mem == Context && b.store) || (a.mem == Context && a.store && b.mem == Guest)))
			// The context must be as expected if there's an exception
			return true;
		if (a.mem == Guest && b.mem == Context)
			return b.offset < stateStart || b.offset + b.size > stateEnd;
		if (a.mem == Context && b.mem == Guest)
			return a.offset < stateStart || a.offset + a.size > stateEnd;
		// Unknown address
		return a.store || b.store || a.mem == Guest || b.mem == Guest;
	}

	bool depends(const Node& a, const Node& b) const
	{
		const u64 aw = a.writes | a.clobbers;
		const u64 bw = b.writes | b.clobbers;
		return (aw & (b.reads | bw)) != 0 || (a.reads & bw) != 0
				|| (a.writesFlags && (b.readsFlags || b.writesFlags)) || (a.readsFlags && b.writesFlags)
				|| memoryConflict(a, b);
	}

	// Number of cycles between the issue of two instructions, or -1 if they are independent
	int distance(const Node& a, const Node& b) const
	{
		if (!depends(a, b))
			return -1;
		if ((a.writes & b.reads) != 0)
		{
			// Addresses are needed one cycle earlier, and the data to store later
			if ((a.writes & b.address) != 0)
				return a.latency + 1;
			if (b.store)
				return std::max(1, a.latency - 1);
			return a.latency;
		}
		if (a.writesFlags && b.readsFlags && a.clobbers == 0)
			return a.unit == Float ? a.latency : 1;
		// Only the order matters
		return 0;
	}

	void schedule(u32 *out)
	{
		const int count = (int)nodes.size();
		if (count <= 2)
		{
			// Same order
			u32 *p = out;
			for (const Node& n : nodes)
			{
				moved(n, p);
				p += n.length;
			}
		}
		else
		{
			for (int i = count - 1; i >= 0; i--)
			{
				int priority = nodes[i].latency;
				for (int j = i + 1; j < count; j++)
				{
					const int d = distance(nodes[i], nodes[j]);
					distances[i][j] = d;
					if (d >= 0)
					{
						priority = std::max(priority, d + nodes[j].priority);
						nodes[j].predecessors++;
					}
				}
				nodes[i].priority = priority;
			}
			bool done[MaxNodes] {};
			int left = count;
			for (int cycle = 0; left > 0; cycle++)
			{
				bool memoryUsed = false;
				bool floatUsed = false;
				for (int slot = 0; slot < 2; slot++)
				{
					int best = -1;
					for (int i = 0; i < count; i++)
					{
						const Node& n = nodes[i];
						if (done[i] || n.predecessors != 0 || n.ready > cycle
								|| (n.unit == Memory && memoryUsed) || (n.unit == Float && floatUsed))
							continue;
						if (best == -1 || n.priority > nodes[best].priority)
							best = i;
					}
					if (best == -1)
						break;
					const Node& n = nodes[best];
					done[best] = true;
					left--;
					moved(n, out);
					for (int k = 0; k < n.length; k++)
						*out++ = n.code[k];
					memoryUsed |= n.unit == Memory;
					floatUsed |= n.unit == Float;
					for (int j = best + 1; j < count; j++)
						if (distances[best][j] >= 0)
						{
							nodes[j].predecessors--;
							nodes[j].ready = std::max(nodes[j].ready, cycle + distances[best][j]);
						}
					if (n.length > 1)
						break;
				}
			}
		}
		nodes.clear();
	}

	void moved(const Node& n, const u32 *to)
	{
		if (n.mmuAccess >= 0)
			newIndices.emplace_back(n.mmuAccess, (u32)(to - codeStart));
	}

	std::vector<MmuAccess> *mmuAccesses = nullptr;
	const u32 *codeStart = nullptr;
	std::vector<std::pair<int, u32>> newIndices;
	const u32 stateStart;
	const u32 stateEnd;
	const u64 handlerReads;
	std::vector<Node> nodes;
	signed char distances[MaxNodes][MaxNodes];
};
