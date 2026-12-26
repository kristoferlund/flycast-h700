#pragma once
#include "types.h"
#include "serialize.h"

namespace aica::dsp
{

struct DSPState
{
	// buffered DSP state
	s32 TEMP[128];	// 24 bits
	s32 MEMS[32];	// 24 bits
	s32 MIXS[16];	// 20 bits
	
	// RBL/RBP (decoded, from aica common regs)
	u32 RBP;
	u32 RBL;

	u32 MDEC_CT;

	// volatile dsp regs
	int SHIFTED;	// 24 bit
	int B;			// 26 bit
	int MEMVAL[4];
	int FRC_REG;	// 13 bit
	int Y_REG;		// 24 bit
	u32 ADRS_REG;	// 13 bit

	bool stopped;	// DSP program is a no-op
	bool dirty;		// DSP program has changed

	void serialize(Serializer& ser)
	{
		ser << TEMP;
		ser << MEMS;
		ser << MIXS;
		ser << RBP;
		ser << RBL;
		ser << MDEC_CT;
	}

	void deserialize(Deserializer& deser)
	{
		deser.skip(4096 * 8, Deserializer::V18);	// DynCode
		deser >> TEMP;
		deser >> MEMS;
		deser >> MIXS;
		deser >> RBP;
		deser >> RBL;
		deser.skip(44, Deserializer::V18);
		deser >> MDEC_CT;
		deser.skip(33596 - 4096 * 8 - sizeof(TEMP) - sizeof(MEMS) - sizeof(MIXS) - 4 * 3 - 44,
				Deserializer::V18);	// other dsp stuff
		if (!deser.rollback())
			dirty = true;
	}
};

extern DSPState state;

void init();
void term();
// Recompile the program if needed. Returns false if there's no program to run.
bool prepare();
void step();
void writeProg(u32 addr);

void recInit();
void recTerm();
void runStep();
void recompile();

struct Instruction
{
	u8 TRA;
	bool TWT;
	u8 TWA;

	bool XSEL;
	u8 YSEL;
	u8 IRA;
	bool IWT;
	u8 IWA;

	bool EWT;
	u8 EWA;
	bool ADRL;
	bool FRCL;
	u8 SHIFT;
	bool YRL;
	bool NEGB;
	bool ZERO;
	bool BSEL;

	bool NOFL;  //MRQ set
	bool TABLE; //MRQ set
	bool MWT;   //MRQ set
	bool MRD;   //MRQ set
	u8 MASA;    //MRQ set
	bool ADREB; //MRQ set
	bool NXADR; //MRQ set
};

//
// DSP worker thread (dsp_thread.cpp)
//
// Runs the DSP program and the final mix of each sample on another core. The emulation thread queues
// everything they depend on and doesn't wait for the result, so the sound data is unchanged and only
// produced slightly later.
// Anything that accesses the DSP state, its registers or its ring buffer must call sync() first.

struct alignas(64) DeferredSample
{
	s32 mixs[16];		// DSP inputs
	u16 outVol[16];		// DSP output level and pan
	s32 mixl;			// direct output, CDDA included
	s32 mixr;
	s32 beep;			// VMU beep
	s16 exts[2];		// CDDA
	u16 mvol;			// master volume register
	bool mute;
};

// Must be followed by commit()
DeferredSample& nextSample();
void commit();
// Hands the queued samples over to the worker thread without waiting for them.
void flush();
void stopThread();

// Samples that have been queued but not known to be complete. Only used by the producer thread.
extern bool samplesPending;
void syncPending();

// Waits until all the queued samples have been output.
static inline void sync() {
	if (samplesPending)
		syncPending();
}
// Same but only if the given aica ram range overlaps the memory used by the DSP
void syncRam(u32 addr, u32 size);

void DecodeInst(const u32 *IPtr, Instruction *i);
u16 DYNACALL PACK(s32 val);
s32 DYNACALL UNPACK(u16 val);

} // namespace aica::dsp
