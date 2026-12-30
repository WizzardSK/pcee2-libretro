// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Achievements.h"
#include "Common.h" // g_ArcadeMode
#include "BuildVersion.h"
#include "CDVD/CDVD.h"
#include "COP0.h"
#include "Cache.h"
#include "Config.h"
#include "Counters.h"
#include "DebugTools/Breakpoints.h"
#include "DebugTools/SymbolImporter.h"
#include "Elfheader.h"
#include "GS.h"
#include "GS/GS.h"
#include "Host.h"
#include "MTGS.h"
#include "MTVU.h"
#include "Patch.h"
#include "R3000A.h"
#include "SIO/Multitap/MultitapProtocol.h"
#include "SIO/Pad/Pad.h"
#include "SIO/Sio.h"
#include "SIO/Sio0.h"
#include "SIO/Sio2.h"
#include "SPU2/spu2.h"
#include "SaveState.h"
#include "StateWrapper.h"
#include "USB/USB.h"
#include "VMManager.h"
#include "VUmicro.h"
#include "ps2/BiosTools.h"

#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/ScopedGuard.h"
#include "common/Timer.h"
#include "common/StringUtil.h"
#include "common/ZipHelpers.h"

#include "IconsFontAwesome.h"
#include "fmt/format.h"

#include <csetjmp>
#include <png.h>

using namespace R5900;

static tlbs s_tlb_backup[std::size(tlb)];
static bool s_keep_code_load; // a runahead load in progress (SaveState_LoadRaw keep_code)

static void PreLoadPrep()
{
	// ensure everything is in sync before we start overwriting stuff.
	if (THREAD_VU1)
		vu1Thread.WaitVU();
	MTGS::WaitGS(false);

	// backup current TLBs, since we're going to overwrite them all
	std::memcpy(s_tlb_backup, tlb, sizeof(s_tlb_backup));

	// clear protected pages, since we don't want to fault loading EE memory
	mmap_ResetBlockTracking();

	VMManager::Internal::ClearCPUExecutionCaches();
}

static void PostLoadPrep()
{
	// time per part, logged every 300 loads (#83)
	static double s_post_ms[4]; static int s_post_n;
	Common::Timer post_timer;
	auto post_mark = [&](int k) { s_post_ms[k] += post_timer.GetTimeMillisecondsAndReset(); };
	resetCache();
	post_mark(0);
//	WriteCP0Status(cpuRegs.CP0.n.Status.val);
	// The old mappings go first, then the restored ones are applied: done
	// entry by entry, an old entry overlapping the restored layout unmapped
	// pages an earlier restored entry had just mapped (a state loaded right at
	// the start, over the BIOS's layout, came up black). Unchanged entries are
	// applied again too, as an overlapping old one may have removed their pages.
	// A runahead state with the TLB the machine already has (nearly always) maps nothing again.
	if (!s_keep_code_load || std::memcmp(s_tlb_backup, tlb, sizeof(s_tlb_backup)) != 0)
	{
		for (int i = 0; i < 48; i++)
		{
			if (std::memcmp(&s_tlb_backup[i], &tlb[i], sizeof(tlbs)) != 0)
				UnmapTLB(s_tlb_backup[i], i);
		}
		for (int i = 0; i < 48; i++)
			MapTLB(tlb[i], i);
	}

	post_mark(1);
	if (EmuConfig.Gamefixes.GoemonTlbHack) GoemonPreloadTlb();
	CBreakPoints::SetSkipFirst(BREAKPOINT_EE, 0);
	CBreakPoints::SetSkipFirst(BREAKPOINT_IOP, 0);

	UpdateVSyncRate(true);
	post_mark(2);

	if (VMManager::Internal::HasBootedELF())
		R5900SymbolImporter.OnElfLoadedInMemory();
	post_mark(3);
	if (++s_post_n == 300)
	{
		INFO_LOG("post load ms: cache {:.2f} tlb {:.2f} vsync {:.2f} symbols {:.2f}",
			s_post_ms[0] / 300, s_post_ms[1] / 300, s_post_ms[2] / 300, s_post_ms[3] / 300);
		s_post_n = 0;
		std::fill(std::begin(s_post_ms), std::end(s_post_ms), 0.0);
	}
}

// --------------------------------------------------------------------------------------
//  SaveStateBase  (implementations)
// --------------------------------------------------------------------------------------
SaveStateBase::SaveStateBase(VmStateBuffer& memblock)
	: m_memory(memblock)
	, m_version(g_SaveVersion)
{
}

void SaveStateBase::PrepBlock(int size)
{
	if (m_error)
		return;

	const int end = m_idx + size;
	if (IsSaving())
	{
		if (static_cast<u32>(end) >= m_memory.size())
			m_memory.resize(static_cast<u32>(end));
	}
	else
	{
		if (m_memory.size() < static_cast<u32>(end))
		{
			Console.Error("(SaveStateBase) Buffer overflow in PrepBlock(), expected %d got %zu", end, m_memory.size());
			m_error = true;
		}
	}
}

bool SaveStateBase::FreezeTag(const char* src)
{
	if (m_error)
		return false;

	char tagspace[32];
	pxAssertMsg(std::strlen(src) < (sizeof(tagspace) - 1), "Tag name exceeds the allowed length");

	std::memset(tagspace, 0, sizeof(tagspace));
	StringUtil::Strlcpy(tagspace, src, sizeof(tagspace));
	Freeze(tagspace);

	if (std::strcmp(tagspace, src) != 0)
	{
		Console.Error(fmt::format("Savestate data corruption detected while reading tag: {}", src));
		m_error = true;
		return false;
	}

	return true;
}

bool SaveStateBase::FreezeBios()
{
	if (!FreezeTag("BIOS"))
		return false;

	// Check the BIOS, and issue a warning if the bios for this state
	// doesn't match the bios currently being used (chances are it'll still
	// work fine, but some games are very picky).

	u32 bioscheck = BiosChecksum;
	char biosdesc[256];
	std::memset(biosdesc, 0, sizeof(biosdesc));
	StringUtil::Strlcpy(biosdesc, BiosDescription, sizeof(biosdesc));

	Freeze(bioscheck);
	Freeze(biosdesc);

	if (bioscheck != BiosChecksum)
	{
		Console.Error("\n  Warning: BIOS Version Mismatch, savestate may be unstable!");
		Console.Error(
			"    Current BIOS:   %s (crc=0x%08x)\n"
			"    Savestate BIOS: %s (crc=0x%08x)\n",
			BiosDescription.c_str(), BiosChecksum,
			biosdesc, bioscheck
		);
	}

	return IsOkay();
}

bool SaveStateBase::FreezeInternals(Error* error)
{
	// Print this until the MTVU problem in gifPathFreeze is taken care of (rama)
	if (THREAD_VU1)
		Console.Warning("MTVU speedhack is enabled, saved states may not be stable");

	Common::Timer vm_timer;
	if (!vmFreeze())
		return false;
	const double s_int_vm_ms = vm_timer.GetTimeMillisecondsAndReset();

	// Second Block - Various CPU Registers and States
	// -----------------------------------------------
	if (!FreezeTag("cpuRegs"))
		return false;

	Freeze(cpuRegs);		// cpu regs + COP0
	Freeze(psxRegs);		// iop regs
	Freeze(fpuRegs);
	Freeze(tlb);			// tlbs
	Freeze(cachedTlbs);		// cached tlbs
	Freeze(AllowParams1);	//OSDConfig written (Fast Boot)
	Freeze(AllowParams2);

	// Third Block - Cycle Timers and Events
	// -------------------------------------
	if (!FreezeTag("Cycles"))
		return false;

	Freeze(EEsCycle);
	Freeze(EEoCycle);
	Freeze(nextDeltaCounter);
	Freeze(nextStartCounter);
	Freeze(psxNextStartCounter);
	Freeze(psxNextDeltaCounter);

	// Fourth Block - EE-related systems
	// ---------------------------------
	if (!FreezeTag("EE-Subsystems"))
		return false;

	// time per part of a load, logged every 300 loads (#83)
	static const char* const s_int_names[] = {"vm", "rcnt", "mem", "gs", "vumicro", "vujit", "vif0", "vif1", "sif",
		"ipu", "ipudma", "gif", "gifdma", "spr", "mtvu", "psxrcnt", "sio", "cdr", "cdvd", "deci2", "inputrec", "handles"};
	static double s_int_ms[std::size(s_int_names)];
	static int s_int_n;
	Common::Timer int_timer;
	int int_k = 1;
	auto int_mark = [&]() { if (IsLoading()) s_int_ms[int_k++] += int_timer.GetTimeMillisecondsAndReset(); };
	if (IsLoading())
		s_int_ms[0] += s_int_vm_ms;

	bool okay = rcntFreeze(); int_mark();
	okay = okay && memFreeze(error); int_mark();
	okay = okay && gsFreeze(); int_mark();
	okay = okay && vuMicroFreeze(); int_mark();
	okay = okay && vuJITFreeze(); int_mark();
	okay = okay && vif0Freeze(); int_mark();
	okay = okay && vif1Freeze(); int_mark();
	okay = okay && sifFreeze(); int_mark();
	okay = okay && ipuFreeze(); int_mark();
	okay = okay && ipuDmaFreeze(); int_mark();
	okay = okay && gifFreeze(); int_mark();
	okay = okay && gifDmaFreeze(); int_mark();
	okay = okay && sprFreeze(); int_mark();
	okay = okay && mtvuFreeze(); int_mark();
	if (!okay)
		return false;

	// Fifth Block - iop-related systems
	// ---------------------------------
	if (!FreezeTag("IOP-Subsystems"))
		return false;

	FreezeMem(iopMem->Sif, sizeof(iopMem->Sif));		// iop's sif memory (not really needed, but oh well)

	okay = okay && psxRcntFreeze(); int_mark();

	// TODO: move all the others over to StateWrapper too...
	if (!okay)
		return false;
	{
		// This is horrible. We need to move the rest over...
		std::optional<StateWrapper::VectorMemoryStream> save_stream;
		std::optional<StateWrapper::ReadOnlyMemoryStream> load_stream;
		if (IsSaving())
			save_stream.emplace();
		else
			load_stream.emplace(&m_memory[m_idx], static_cast<int>(m_memory.size()) - m_idx);

		StateWrapper sw(IsSaving() ? static_cast<StateWrapper::IStream*>(&save_stream.value()) :
									 static_cast<StateWrapper::IStream*>(&load_stream.value()),
			IsSaving() ? StateWrapper::Mode::Write : StateWrapper::Mode::Read, g_SaveVersion);

		okay = okay && g_Sio0.DoState(sw);
		okay = okay && g_Sio2.DoState(sw);
		okay = okay && g_MultitapArr.at(0).DoState(sw);
		okay = okay && g_MultitapArr.at(1).DoState(sw);

		if (!okay || !sw.IsGood())
			return false;

		if (IsSaving())
		{
			FreezeMem(const_cast<u8*>(save_stream->GetBuffer().data()), save_stream->GetPosition());
		}
		else
		{
			const int new_idx = m_idx + static_cast<int>(load_stream->GetPosition());
			if (static_cast<size_t>(new_idx) >= m_memory.size())
				return false;

			m_idx = new_idx;
		}
	}

	int_mark();
	okay = okay && cdrFreeze(); int_mark();
	okay = okay && cdvdFreeze(); int_mark();

	// technically this is HLE BIOS territory, but we don't have enough such stuff
	// to merit an HLE Bios sub-section... yet.
	okay = okay && deci2Freeze(); int_mark();

	okay = okay && InputRecordingFreeze(); int_mark();

	okay = okay && handleFreeze(); //file handles

	if (IsLoading())
	{
		s_int_ms[int_k] += int_timer.GetTimeMillisecondsAndReset();
		if (++s_int_n == 300)
		{
			std::string line = "internals ms:";
			for (size_t k = 0; k < std::size(s_int_names); k++)
				line += fmt::format(" {} {:.2f}", s_int_names[k], s_int_ms[k] / 300);
			INFO_LOG("{}", line);
			s_int_n = 0;
			std::fill(std::begin(s_int_ms), std::end(s_int_ms), 0.0);
		}
	}
	return okay;
}


// --------------------------------------------------------------------------------------
//  memSavingState (implementations)
// --------------------------------------------------------------------------------------
// uncompressed to/from memory state saves implementation

memSavingState::memSavingState(VmStateBuffer& save_to)
	: SaveStateBase(save_to)
{
}

// Saving of state data
void memSavingState::FreezeMem(void* data, int size)
{
	if (!size) return;

	const int new_size = m_idx + size;
	if (static_cast<u32>(new_size) > m_memory.size())
		m_memory.resize(static_cast<u32>(new_size));

	std::memcpy(&m_memory[m_idx], data, size);
	m_idx += size;
}

// --------------------------------------------------------------------------------------
//  memLoadingState  (implementations)
// --------------------------------------------------------------------------------------
memLoadingState::memLoadingState(const VmStateBuffer& load_from)
	: SaveStateBase(const_cast<VmStateBuffer&>(load_from))
{
}

// Loading of state data from a memory buffer...
void memLoadingState::FreezeMem( void* data, int size )
{
	if (static_cast<u32>(m_idx + size) > m_memory.size())
		m_error = true;

	if (m_error)
	{
		std::memset(data, 0, size);
		return;
	}

	const u8* const src = &m_memory[m_idx];
	m_idx += size;
	std::memcpy(data, src, size);
}

static const char* EntryFilename_StateVersion = "PCSX2 Savestate Version.id";
static const char* EntryFilename_Screenshot = "Screenshot.png";
static const char* EntryFilename_InternalStructures = "PCSX2 Internal Structures.dat";
static constexpr u32 STATE_PCSX2_VERSION_SIZE = 32;

struct SysState_Component
{
	const char* name;
	int (*freeze)(FreezeAction, freezeData*);
};

static int SysState_MTGSFreeze(FreezeAction mode, freezeData* fP)
{
	MTGS::FreezeData sstate = { fP, 0 };
	MTGS::Freeze(mode, sstate);
	return sstate.retval;
}

// An entry's bytes when a state is loaded: from the zip (state files) or straight from memory
// (the raw states libretro's serialize writes, SaveState_SaveRaw)
class StateEntryReader
{
public:
	virtual ~StateEntryReader() = default;
	// up to size bytes into dst; the count read
	virtual s64 Read(void* dst, size_t size) = 0;
	// the rest of the entry
	virtual std::optional<std::vector<u8>> ReadAll() = 0;
};

class ZipStateEntryReader final : public StateEntryReader
{
public:
	explicit ZipStateEntryReader(zip_file_t* zf) : m_zf(zf) {}
	s64 Read(void* dst, size_t size) override { return zip_fread(m_zf, dst, size); }
	std::optional<std::vector<u8>> ReadAll() override { return ReadBinaryFileInZip(m_zf); }

private:
	zip_file_t* m_zf;
};

class MemoryStateEntryReader final : public StateEntryReader
{
public:
	MemoryStateEntryReader(const u8* data, size_t size) : m_data(data), m_size(size) {}
	s64 Read(void* dst, size_t size) override
	{
		const size_t n = std::min(size, m_size - m_pos);
		std::memcpy(dst, m_data + m_pos, n);
		m_pos += n;
		return static_cast<s64>(n);
	}
	std::optional<std::vector<u8>> ReadAll() override
	{
		std::vector<u8> v(m_data + m_pos, m_data + m_size);
		m_pos = m_size;
		return v;
	}

private:
	const u8* m_data;
	size_t m_size;
	size_t m_pos = 0;
};

static constexpr SysState_Component SPU2_{ "SPU2", SPU2freeze };
static constexpr SysState_Component GS{ "GS", SysState_MTGSFreeze };

static bool SysState_ComponentFreezeIn(StateEntryReader* zf, SysState_Component comp)
{
	if (!zf)
		return true;

	freezeData fP = { 0, nullptr };
	if (comp.freeze(FreezeAction::Size, &fP) != 0)
		fP.size = 0;

	DevCon.WriteLn("  Loading %s", comp.name);

	std::unique_ptr<u8[]> data;
	if (fP.size > 0)
	{
		data = std::make_unique<u8[]>(fP.size);
		fP.data = data.get();

		if (zf->Read(data.get(), fP.size) != static_cast<s64>(fP.size))
		{
			Console.Error(fmt::format("* {}: Failed to decompress save data", comp.name));
			return false;
		}
	}

	if (comp.freeze(FreezeAction::Load, &fP) != 0)
	{
		Console.Error(fmt::format("* {}: Failed to load freeze data", comp.name));
		return false;
	}

	return true;
}

static bool SysState_ComponentFreezeOut(SaveStateBase& writer, SysState_Component comp)
{
	freezeData fP = {};
	if (comp.freeze(FreezeAction::Size, &fP) != 0)
	{
		Console.Error(fmt::format("* {}: Failed to get freeze size", comp.name));
		return false;
	}

	if (fP.size == 0)
		return true;

	const int size = fP.size;
	writer.PrepBlock(size);

	DevCon.WriteLn("  Saving %s", comp.name);

	fP.data = writer.GetBlockPtr();
	if (comp.freeze(FreezeAction::Save, &fP) != 0)
	{
		Console.Error(fmt::format("* {}: Failed to save freeze data", comp.name));
		return false;
	}

	writer.CommitBlock(size);
	return true;
}

static bool SysState_ComponentFreezeInNew(StateEntryReader* zf, const char* name, bool(*do_state_func)(StateWrapper&))
{
	// TODO: We could decompress on the fly here for a little bit more speed.
	std::vector<u8> data;
	if (zf)
	{
		std::optional<std::vector<u8>> optdata(zf->ReadAll());
		if (optdata.has_value())
			data = std::move(optdata.value());
	}

	StateWrapper::ReadOnlyMemoryStream stream(data.empty() ? nullptr : data.data(), data.size());
	StateWrapper sw(&stream, StateWrapper::Mode::Read, g_SaveVersion);

	return do_state_func(sw);
}

static bool SysState_ComponentFreezeOutNew(SaveStateBase& writer, const char* name, u32 reserve, bool (*do_state_func)(StateWrapper&))
{
	StateWrapper::VectorMemoryStream stream(reserve);
	StateWrapper sw(&stream, StateWrapper::Mode::Write, g_SaveVersion);

	if (!do_state_func(sw))
		return false;

	const int size = static_cast<int>(stream.GetBuffer().size());
	if (size > 0)
	{
		writer.PrepBlock(size);
		std::memcpy(writer.GetBlockPtr(), stream.GetBuffer().data(), size);
		writer.CommitBlock(size);
	}

	return true;
}

// --------------------------------------------------------------------------------------
//  BaseSavestateEntry
// --------------------------------------------------------------------------------------
class BaseSavestateEntry
{
protected:
	BaseSavestateEntry() = default;

public:
	virtual ~BaseSavestateEntry() = default;

	virtual const char* GetFilename() const = 0;
	virtual bool FreezeIn(StateEntryReader* zf) const = 0;
	virtual bool FreezeOut(SaveStateBase& writer) const = 0;
	virtual bool IsRequired() const = 0;
	// a plain block of memory the raw state copies straight from (false: FreezeOut writes it)
	virtual bool RawSource(const u8** ptr, u32* size) const { return false; }
};

class MemorySavestateEntry : public BaseSavestateEntry
{
protected:
	MemorySavestateEntry() {}
	virtual ~MemorySavestateEntry() = default;

public:
	virtual bool FreezeIn(StateEntryReader* zf) const;
	virtual bool FreezeOut(SaveStateBase& writer) const;
	virtual bool IsRequired() const { return true; }
	bool RawSource(const u8** ptr, u32* size) const override
	{
		*ptr = GetDataPtr();
		*size = GetDataSize();
		return true;
	}

protected:
	virtual u8* GetDataPtr() const = 0;
	virtual u32 GetDataSize() const = 0;
};

bool MemorySavestateEntry::FreezeIn(StateEntryReader* zf) const
{
	const u32 expectedSize = GetDataSize();
	const s64 bytesRead = zf->Read(GetDataPtr(), expectedSize);
	if (bytesRead != static_cast<s64>(expectedSize))
	{
		Console.WriteLn(Color_Yellow, " '%s' is incomplete (expected 0x%x bytes, loading only 0x%x bytes)",
			GetFilename(), expectedSize, static_cast<u32>(bytesRead));
	}

	return true;
}

bool MemorySavestateEntry::FreezeOut(SaveStateBase& writer) const
{
	writer.FreezeMem(GetDataPtr(), GetDataSize());
	return writer.IsOkay();
}

// --------------------------------------------------------------------------------------
//  SavestateEntry_* (EmotionMemory, IopMemory, etc)
// --------------------------------------------------------------------------------------
// Implementation Rationale:
//  The address locations of PS2 virtual memory components is fully dynamic, so we need to
//  resolve the pointers at the time they are requested (eeMem, iopMem, etc).  Thusly, we
//  cannot use static struct member initializers -- we need virtual functions that compute
//  and resolve the addresses on-demand instead... --air

class SavestateEntry_EmotionMemory final : public MemorySavestateEntry
{
public:
	~SavestateEntry_EmotionMemory() override = default;

	const char* GetFilename() const override { return "eeMemory.bin"; }
	u8* GetDataPtr() const override { return eeMem->Main; }
	uint GetDataSize() const override { return Ps2MemSize::ExposedRam; }

	virtual bool FreezeIn(StateEntryReader* zf) const override
	{
		return MemorySavestateEntry::FreezeIn(zf);
	}
};

class SavestateEntry_IopMemory final : public MemorySavestateEntry
{
public:
	~SavestateEntry_IopMemory() override = default;

	const char* GetFilename() const override { return "iopMemory.bin"; }
	u8* GetDataPtr() const override { return iopMem->Main; }
	uint GetDataSize() const override { return Ps2MemSize::ExposedIopRam; }
};

#include "DEV9/ACRAM.h"
#include "DEV9/ACSRAM.h"
#include "DEV9/ACJV.h"

// The Namco System 246/256 board's memories: written only while an arcade game
// runs (an empty entry otherwise), and optional, so states of retail games and
// states from builds without the board load as before
class ArcadeMemorySavestateEntry : public MemorySavestateEntry
{
public:
	bool FreezeIn(StateEntryReader* zf) const override
	{
		if (!zf || !g_ArcadeMode || !GetDataPtr())
			return true;
		return MemorySavestateEntry::FreezeIn(zf);
	}
	bool FreezeOut(SaveStateBase& writer) const override
	{
		if (!g_ArcadeMode || !GetDataPtr())
			return writer.IsOkay();
		return MemorySavestateEntry::FreezeOut(writer);
	}
	bool RawSource(const u8** ptr, u32* size) const override
	{
		if (!g_ArcadeMode || !GetDataPtr())
		{
			*ptr = nullptr;
			*size = 0;
			return true;
		}
		return MemorySavestateEntry::RawSource(ptr, size);
	}
	bool IsRequired() const override { return false; }
};

class SavestateEntry_ACRAM final : public ArcadeMemorySavestateEntry
{
public:
	const char* GetFilename() const override { return "ACRAM.bin"; }
	u8* GetDataPtr() const override { return ACRAM::mem; }
	u32 GetDataSize() const override { return ACRAM_MAX_SIZE; }
};

class SavestateEntry_ACSRAM final : public ArcadeMemorySavestateEntry
{
public:
	const char* GetFilename() const override { return "ACSRAM.bin"; }
	u8* GetDataPtr() const override { return ACSRAM::buffer; }
	u32 GetDataSize() const override { return ACSRAM_MAX_SIZE; }
};

// the coin counters; if anything else of the JVS needs keeping, move to a struct
class SavestateEntry_JVSSTATE final : public ArcadeMemorySavestateEntry
{
public:
	const char* GetFilename() const override { return "jvs_state.bin"; }
	u8* GetDataPtr() const override { return (u8*)ACJV::coin; }
	u32 GetDataSize() const override { return sizeof(ACJV::coin); }
};

class SavestateEntry_HwRegs final : public MemorySavestateEntry
{
public:
	~SavestateEntry_HwRegs() override = default;

	const char* GetFilename() const override { return "eeHwRegs.bin"; }
	u8* GetDataPtr() const override { return eeHw; }
	uint GetDataSize() const override { return sizeof(eeHw); }
};

class SavestateEntry_IopHwRegs final : public MemorySavestateEntry
{
public:
	~SavestateEntry_IopHwRegs() = default;

	const char* GetFilename() const override { return "iopHwRegs.bin"; }
	u8* GetDataPtr() const override { return iopHw; }
	uint GetDataSize() const override { return sizeof(iopHw); }
};

class SavestateEntry_Scratchpad final : public MemorySavestateEntry
{
public:
	~SavestateEntry_Scratchpad() = default;

	const char* GetFilename() const override { return "Scratchpad.bin"; }
	u8* GetDataPtr() const override { return eeMem->Scratch; }
	uint GetDataSize() const override { return sizeof(eeMem->Scratch); }
};

class SavestateEntry_VU0mem final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU0mem() = default;

	const char* GetFilename() const override { return "vu0Memory.bin"; }
	u8* GetDataPtr() const override { return vuRegs[0].Mem; }
	uint GetDataSize() const override { return VU0_MEMSIZE; }
};

class SavestateEntry_VU1mem final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU1mem() = default;

	const char* GetFilename() const override { return "vu1Memory.bin"; }
	u8* GetDataPtr() const override { return vuRegs[1].Mem; }
	uint GetDataSize() const override { return VU1_MEMSIZE; }
};

class SavestateEntry_VU0prog final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU0prog() = default;

	const char* GetFilename() const override { return "vu0MicroMem.bin"; }
	u8* GetDataPtr() const override { return vuRegs[0].Micro; }
	uint GetDataSize() const override { return VU0_PROGSIZE; }
};

class SavestateEntry_VU1prog final : public MemorySavestateEntry
{
public:
	~SavestateEntry_VU1prog() = default;

	const char* GetFilename() const override { return "vu1MicroMem.bin"; }
	u8* GetDataPtr() const override { return vuRegs[1].Micro; }
	uint GetDataSize() const override { return VU1_PROGSIZE; }
};

class SavestateEntry_SPU2 final : public BaseSavestateEntry
{
public:
	~SavestateEntry_SPU2() override = default;

	const char* GetFilename() const override { return "SPU2.bin"; }
	bool FreezeIn(StateEntryReader* zf) const override { return SysState_ComponentFreezeIn(zf, SPU2_); }
	bool FreezeOut(SaveStateBase& writer) const override { return SysState_ComponentFreezeOut(writer, SPU2_); }
	bool IsRequired() const override { return true; }
};

class SavestateEntry_USB final : public BaseSavestateEntry
{
public:
	~SavestateEntry_USB() override = default;

	const char* GetFilename() const override { return "USB.bin"; }
	bool FreezeIn(StateEntryReader* zf) const override { return SysState_ComponentFreezeInNew(zf, "USB", &USB::DoState); }
	bool FreezeOut(SaveStateBase& writer) const override { return SysState_ComponentFreezeOutNew(writer, "USB", 16 * 1024, &USB::DoState); }
	bool IsRequired() const override { return false; }
};

class SavestateEntry_PAD final : public BaseSavestateEntry
{
public:
	~SavestateEntry_PAD() override = default;

	const char* GetFilename() const override { return "PAD.bin"; }
	bool FreezeIn(StateEntryReader* zf) const override { return SysState_ComponentFreezeInNew(zf, "PAD", &Pad::Freeze); }
	bool FreezeOut(SaveStateBase& writer) const override { return SysState_ComponentFreezeOutNew(writer, "PAD", 16 * 1024, &Pad::Freeze); }
	bool IsRequired() const override { return true; }
};

class SavestateEntry_GS final : public BaseSavestateEntry
{
public:
	~SavestateEntry_GS() = default;

	const char* GetFilename() const { return "GS.bin"; }
	bool FreezeIn(StateEntryReader* zf) const { return SysState_ComponentFreezeIn(zf, GS); }
	bool FreezeOut(SaveStateBase& writer) const { return SysState_ComponentFreezeOut(writer, GS); }
	bool IsRequired() const { return true; }
};

class SaveStateEntry_Achievements final : public BaseSavestateEntry
{
	~SaveStateEntry_Achievements() override = default;

	const char* GetFilename() const override { return "Achievements.bin"; }
	bool FreezeIn(StateEntryReader* zf) const override
	{
		if (!Achievements::IsActive())
			return true;

		std::optional<std::vector<u8>> data;
		if (zf)
			data = zf->ReadAll();

		if (data.has_value())
			Achievements::LoadState(data.value());
		else
			Achievements::LoadState(std::span<const u8>());

		return true;
	}

	bool FreezeOut(SaveStateBase& writer) const override
	{
		if (!Achievements::IsActive())
			return true;

		Achievements::SaveState(writer);
		return writer.IsOkay();
	}

	bool IsRequired() const override { return false; }
};

// (cpuRegs, iopRegs, VPU/GIF/DMAC structures should all remain as part of a larger unified
//  block, since they're all PCSX2-dependent and having separate files in the archie for them
//  would not be useful).
//

static const std::unique_ptr<BaseSavestateEntry> SavestateEntries[] = {
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_EmotionMemory),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_IopMemory),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_ACRAM),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_ACSRAM),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_JVSSTATE),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_HwRegs),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_IopHwRegs),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_Scratchpad),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU0mem),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU1mem),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU0prog),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_VU1prog),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_SPU2),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_USB),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_PAD),
	std::unique_ptr<BaseSavestateEntry>(new SavestateEntry_GS),
	std::unique_ptr<BaseSavestateEntry>(new SaveStateEntry_Achievements),
};

std::unique_ptr<ArchiveEntryList> SaveState_DownloadState(Error* error)
{
	std::unique_ptr<ArchiveEntryList> destlist = std::make_unique<ArchiveEntryList>();
	destlist->GetBuffer().resize(1024 * 1024 * 64);

	memSavingState saveme(destlist->GetBuffer());
	ArchiveEntry internals(EntryFilename_InternalStructures);
	internals.SetDataIndex(saveme.GetCurrentPos());

	if (!saveme.FreezeBios())
	{
		Error::SetString(error, "FreezeBios() failed");
		return nullptr;
	}

	if (!saveme.FreezeInternals(error))
	{
		if (!error->IsValid())
			Error::SetString(error, "FreezeInternals() failed");

		return nullptr;
	}

	internals.SetDataSize(saveme.GetCurrentPos() - internals.GetDataIndex());
	destlist->Add(internals);

	for (const std::unique_ptr<BaseSavestateEntry>& entry : SavestateEntries)
	{
		uint startpos = saveme.GetCurrentPos();
		if (!entry->FreezeOut(saveme))
		{
			Error::SetString(error, fmt::format("FreezeOut() failed for {}.", entry->GetFilename()));
			destlist.reset();
			break;
		}

		destlist->Add(
			ArchiveEntry(entry->GetFilename())
				.SetDataIndex(startpos)
				.SetDataSize(saveme.GetCurrentPos() - startpos));
	}

	return destlist;
}

std::unique_ptr<SaveStateScreenshotData> SaveState_SaveScreenshot()
{
	static constexpr u32 SCREENSHOT_WIDTH = 640;
	static constexpr u32 SCREENSHOT_HEIGHT = 480;

	u32 width, height;
	std::vector<u32> pixels;
	if (!MTGS::SaveMemorySnapshot(SCREENSHOT_WIDTH, SCREENSHOT_HEIGHT, true, false, &width, &height, &pixels))
	{
		// saving failed for some reason, device lost?
		return nullptr;
	}

	std::unique_ptr<SaveStateScreenshotData> data = std::make_unique<SaveStateScreenshotData>();
	data->width = width;
	data->height = height;
	data->pixels = std::move(pixels);
	return data;
}

static bool SaveState_CompressScreenshot(SaveStateScreenshotData* data, zip_t* zf)
{
	zip_error_t ze = {};
	zip_source_t* const zs = zip_source_buffer_create(nullptr, 0, 0, &ze);
	if (!zs)
		return false;

	if (zip_source_begin_write(zs) != 0)
	{
		zip_source_free(zs);
		return false;
	}

	ScopedGuard zs_free([zs]() { zip_source_free(zs); });

	png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	png_infop info_ptr = nullptr;
	if (!png_ptr)
		return false;

	ScopedGuard cleanup([&png_ptr, &info_ptr]() {
		if (png_ptr)
			png_destroy_write_struct(&png_ptr, info_ptr ? &info_ptr : nullptr);
	});

	info_ptr = png_create_info_struct(png_ptr);
	if (!info_ptr)
		return false;

	if (setjmp(png_jmpbuf(png_ptr)))
		return false;

	png_set_write_fn(png_ptr, zs, [](png_structp png_ptr, png_bytep data_ptr, png_size_t size) {
		zip_source_write(static_cast<zip_source_t*>(png_get_io_ptr(png_ptr)), data_ptr, size);
	}, [](png_structp png_ptr) {});
	png_set_compression_level(png_ptr, 5);
	png_set_IHDR(png_ptr, info_ptr, data->width, data->height, 8, PNG_COLOR_TYPE_RGBA,
		PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png_ptr, info_ptr);

	for (u32 y = 0; y < data->height; ++y)
	{
		// ensure the alpha channel is set to opaque
		u32* row = &data->pixels[y * data->width];
		for (u32 x = 0; x < data->width; x++)
			row[x] |= 0xFF000000u;

		png_write_row(png_ptr, reinterpret_cast<png_bytep>(row));
	}

	png_write_end(png_ptr, nullptr);

	if (zip_source_commit_write(zs) != 0)
		return false;

	const s64 file_index = zip_file_add(zf, EntryFilename_Screenshot, zs, 0);
	if (file_index < 0)
		return false;

	// png is already compressed, no point doing it twice
	zip_set_file_compression(zf, file_index, ZIP_CM_STORE, 0);

	// source is now owned by the zip file for later compression
	zs_free.Cancel();
	return true;
}

static bool SaveState_ReadScreenshot(zip_t* zf, u32* out_width, u32* out_height, std::vector<u32>* out_pixels)
{
	auto zff = zip_fopen_managed(zf, EntryFilename_Screenshot, 0);
	if (!zff)
		return false;

	png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	if (!png_ptr)
		return false;

	png_infop info_ptr = png_create_info_struct(png_ptr);
	if (!info_ptr)
	{
		png_destroy_read_struct(&png_ptr, nullptr, nullptr);
		return false;
	}

	ScopedGuard cleanup([&png_ptr, &info_ptr]() {
		png_destroy_read_struct(&png_ptr, &info_ptr, nullptr);
	});

	if (setjmp(png_jmpbuf(png_ptr)))
		return false;

	png_set_read_fn(png_ptr, zff.get(), [](png_structp png_ptr, png_bytep data_ptr, png_size_t size) {
		zip_fread(static_cast<zip_file_t*>(png_get_io_ptr(png_ptr)), data_ptr, size);
	});

	png_read_info(png_ptr, info_ptr);

	png_uint_32 width = 0;
	png_uint_32 height = 0;
	int bitDepth = 0;
	int colorType = -1;
	if (png_get_IHDR(png_ptr, info_ptr, &width, &height, &bitDepth, &colorType, nullptr, nullptr, nullptr) != 1 ||
		width == 0 || height == 0)
	{
		return false;
	}

	const png_uint_32 bytesPerRow = png_get_rowbytes(png_ptr, info_ptr);
	std::vector<u8> rowData(bytesPerRow);

	*out_width = width;
	*out_height = height;
	out_pixels->resize(width * height);

	for (u32 y = 0; y < height; y++)
	{
		png_read_row(png_ptr, static_cast<png_bytep>(rowData.data()), nullptr);

		const u8* row_ptr = rowData.data();
		u32* out_ptr = &out_pixels->at(y * width);
		if (colorType == PNG_COLOR_TYPE_RGB)
		{
			for (u32 x = 0; x < width; x++)
			{
				u32 pixel = static_cast<u32>(*(row_ptr)++);
				pixel |= static_cast<u32>(*(row_ptr)++) << 8;
				pixel |= static_cast<u32>(*(row_ptr)++) << 16;
				pixel |= static_cast<u32>(*(row_ptr)++) << 24;
				*(out_ptr++) = pixel | 0xFF000000u; // make opaque
			}
		}
		else if (colorType == PNG_COLOR_TYPE_RGBA)
		{
			for (u32 x = 0; x < width; x++)
			{
				u32 pixel;
				std::memcpy(&pixel, row_ptr, sizeof(u32));
				row_ptr += sizeof(u32);
				*(out_ptr++) = pixel | 0xFF000000u; // make opaque
			}
		}
	}

	return true;
}

// --------------------------------------------------------------------------------------
//  CompressThread_VmState
// --------------------------------------------------------------------------------------
static bool SaveState_AddToZip(zip_t* zf, ArchiveEntryList* srclist, SaveStateScreenshotData* screenshot)
{
	u32 compression = ZIP_CM_DEFAULT;
	u32 compression_level = 0;

	if (EmuConfig.Savestate.CompressionType == SavestateCompressionMethod::Zstandard)
	{
		compression = ZIP_CM_ZSTD;

		if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Low)
			compression_level = 1;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Medium)
			compression_level = 3;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::High)
			compression_level = 10;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::VeryHigh)
			compression_level = 22;
	}
	else if (EmuConfig.Savestate.CompressionType == SavestateCompressionMethod::Deflate)
	{
		compression = ZIP_CM_DEFLATE;
		if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Low)
			compression_level = 1;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::Medium)
			compression_level = 5;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::High)
			compression_level = 7;
		else if (EmuConfig.Savestate.CompressionRatio == SavestateCompressionLevel::VeryHigh)
			compression_level = 9;
	}
	else if (EmuConfig.Savestate.CompressionType == SavestateCompressionMethod::Uncompressed)
	{
		compression = ZIP_CM_STORE;
		compression_level = 0;
	}

	// version indicator
	{
		struct VersionIndicator
		{
			u32 save_version;
			char version[STATE_PCSX2_VERSION_SIZE];
		};

		VersionIndicator* vi = static_cast<VersionIndicator*>(std::malloc(sizeof(VersionIndicator)));
		vi->save_version = g_SaveVersion;
		if (BuildVersion::GitTaggedCommit)
		{
			StringUtil::Strlcpy(vi->version, BuildVersion::GitTag, std::size(vi->version));
		}
		else
		{
			StringUtil::Strlcpy(vi->version, "Unknown", std::size(vi->version));
		}

		zip_source_t* const zs = zip_source_buffer(zf, vi, sizeof(*vi), 1);
		if (!zs)
		{
			std::free(vi);
			return false;
		}

		// NOTE: Source should not be freed if successful.
		const s64 fi = zip_file_add(zf, EntryFilename_StateVersion, zs, ZIP_FL_ENC_UTF_8);
		if (fi < 0)
		{
			zip_source_free(zs);
			return false;
		}

		// Don't compress the version indicator file so that builds that don't
		// support a given compression method can at least still read it.
		zip_set_file_compression(zf, fi, ZIP_CM_STORE, 0);
	}

	const uint listlen = srclist->GetLength();
	for (uint i = 0; i < listlen; ++i)
	{
		const ArchiveEntry& entry = (*srclist)[i];
		if (!entry.GetDataSize())
			continue;

		zip_source_t* const zs = zip_source_buffer(zf, srclist->GetPtr(entry.GetDataIndex()), entry.GetDataSize(), 0);
		if (!zs)
			return false;

		const s64 fi = zip_file_add(zf, entry.GetFilename().c_str(), zs, ZIP_FL_ENC_UTF_8);
		if (fi < 0)
		{
			zip_source_free(zs);
			return false;
		}

		zip_set_file_compression(zf, fi, compression, compression_level);
	}

	if (screenshot)
	{
		if (!SaveState_CompressScreenshot(screenshot, zf))
			return false;
	}

	return true;
}

bool SaveState_ZipToDisk(
	std::unique_ptr<ArchiveEntryList> srclist, std::unique_ptr<SaveStateScreenshotData> screenshot,
	const char* filename, Error* error)
{
	zip_error_t ze = {};
	zip_source_t* zs = zip_source_file_create(filename, 0, 0, &ze);
	zip_t* zf = nullptr;
	if (zs && !(zf = zip_open_from_source(zs, ZIP_CREATE | ZIP_TRUNCATE, &ze)))
	{
		Error::SetStringFmt(error,
			TRANSLATE_FS("SaveState", "Failed to open zip file '{}' for save state: {}."),
			filename, zip_error_strerror(&ze));

		// have to clean up source
		zip_source_free(zs);
		return false;
	}

	// discard zip file if we fail saving something
	if (!SaveState_AddToZip(zf, srclist.get(), screenshot.get()))
	{
		Error::SetStringFmt(error,
			TRANSLATE_FS("SaveState", "Failed to save state to zip file '{}'."), filename);
		zip_discard(zf);
		return false;
	}

	// force the zip to close, this is the expensive part with libzip.
	if (zip_close(zf) != 0)
	{
		Error::SetStringFmt(error,
			TRANSLATE_FS("SaveState", "Failed to save state to zip file '{}': {}."), filename, zip_strerror(zf));
		zip_discard(zf);
		return false;
	}

	return true;
}

bool SaveState_ZipToBuffer(std::unique_ptr<ArchiveEntryList> srclist, std::vector<u8>* out_buffer, Error* error)
{
	zip_error_t ze = {};
	zip_source_t* zs = zip_source_buffer_create(nullptr, 0, 0, &ze);
	zip_t* zf = nullptr;
	if (zs && !(zf = zip_open_from_source(zs, ZIP_TRUNCATE, &ze)))
	{
		Error::SetString(error, fmt::format("Failed to open in-memory zip for save state: {}", zip_error_strerror(&ze)));
		zip_source_free(zs);
		return false;
	}

	// keep the source alive past zip_close() so we can read the data back
	zip_source_keep(zs);

	if (!SaveState_AddToZip(zf, srclist.get(), nullptr))
	{
		Error::SetString(error, "Failed to add state data to in-memory zip.");
		zip_discard(zf);
		zip_source_free(zs);
		return false;
	}

	if (zip_close(zf) != 0)
	{
		Error::SetString(error, fmt::format("Failed to finalize in-memory zip: {}", zip_strerror(zf)));
		zip_discard(zf);
		zip_source_free(zs);
		return false;
	}

	bool result = false;
	if (zip_source_open(zs) == 0)
	{
		zip_source_seek(zs, 0, SEEK_END);
		const zip_int64_t size = zip_source_tell(zs);
		zip_source_seek(zs, 0, SEEK_SET);
		if (size > 0)
		{
			out_buffer->resize(static_cast<size_t>(size));
			result = (zip_source_read(zs, out_buffer->data(), out_buffer->size()) == size);
		}
		zip_source_close(zs);
	}
	zip_source_free(zs);

	if (!result)
		Error::SetString(error, "Failed to read back in-memory zip data.");

	return result;
}

bool SaveState_ReadScreenshot(const std::string& filename, u32* out_width, u32* out_height, std::vector<u32>* out_pixels)
{
	zip_error_t ze = {};
	auto zf = zip_open_managed(filename.c_str(), ZIP_RDONLY, &ze);
	if (!zf)
	{
		Console.Error("Failed to open zip file '%s' for save state screenshot: %s", filename.c_str(), zip_error_strerror(&ze));
		return false;
	}

	return SaveState_ReadScreenshot(zf.get(), out_width, out_height, out_pixels);
}

static bool CheckVersion(const std::string& filename, zip_t* zf, Error* error)
{
	u32 savever;

	auto zff = zip_fopen_managed(zf, EntryFilename_StateVersion, 0);
	if (!zff || zip_fread(zff.get(), &savever, sizeof(savever)) != sizeof(savever))
	{
		Error::SetString(error, "Savestate file does not contain version indicator.");
		return false;
	}

	char version_string[STATE_PCSX2_VERSION_SIZE];
	if (zip_fread(zff.get(), version_string, STATE_PCSX2_VERSION_SIZE) == STATE_PCSX2_VERSION_SIZE)
		version_string[STATE_PCSX2_VERSION_SIZE - 1] = 0;
	else
		StringUtil::Strlcpy(version_string, "Unknown", std::size(version_string));

	// Major version mismatch.  Means we can't load this savestate at all.  Support for it
	// was removed entirely.
	// check for a "minor" version incompatibility; which happens if the savestate being loaded is a newer version
	// than the emulator recognizes.  99% chance that trying to load it will just corrupt emulation or crash.
	if (savever > g_SaveVersion || (savever >> 16) != (g_SaveVersion >> 16))
	{
		std::string current_emulator_version = BuildVersion::GitTag;
		if (current_emulator_version.empty())
		{
			current_emulator_version = "Unknown";
		}
		Error::SetString(error, fmt::format(TRANSLATE_FS("SaveState","This save state was created with PCSX2 version {0}. It is no longer compatible "
											"with your current PCSX2 version {1}.\n\n"
											"If you have any unsaved progress on this save state, you can download the compatible PCSX2 version {0} "
											"from pcsx2.net, load the save state, and save your progress to the memory card."),
											version_string, current_emulator_version));
		return false;
	}

	return true;
}

static zip_int64_t CheckFileExistsInState(zip_t* zf, const char* name, bool required)
{
	zip_int64_t index = zip_name_locate(zf, name, /*ZIP_FL_NOCASE*/ 0);
	if (index >= 0)
	{
		DevCon.WriteLn(Color_Green, " ... found '%s'", name);
		return index;
	}

	if (required)
		Console.WriteLn(Color_Red, " ... not found '%s'!", name);
	else
		DevCon.WriteLn(Color_Red, " ... not found '%s'!", name);

	return index;
}

static bool LoadInternalStructuresState(zip_t* zf, s64 index, Error* error)
{
	zip_stat_t zst;
	if (zip_stat_index(zf, index, 0, &zst) != 0 || zst.size > std::numeric_limits<int>::max())
		return false;

	// Load all the internal data
	auto zff = zip_fopen_index_managed(zf, index, 0);
	if (!zff)
		return false;

	std::vector<u8> buffer(zst.size);
	if (zip_fread(zff.get(), buffer.data(), buffer.size()) != static_cast<zip_int64_t>(buffer.size()))
		return false;

	memLoadingState state(buffer);
	if (!state.FreezeBios())
		return false;
	
	if (!state.FreezeInternals(error))
		return false;

	return true;
}

static bool SaveState_UnzipFromZipObject(const std::string& filename, zip_t* zf, Error* error);

bool SaveState_UnzipFromDisk(const std::string& filename, Error* error)
{
	zip_error_t ze = {};
	auto zf = zip_open_managed(filename.c_str(), ZIP_RDONLY, &ze);
	if (!zf)
	{
		Console.Error("Failed to open zip file '%s' for save state load: %s", filename.c_str(), zip_error_strerror(&ze));
		if (zip_error_code_zip(&ze) == ZIP_ER_NOENT)
			Error::SetString(error, "Savestate file does not exist.");
		else
			Error::SetString(error, fmt::format("Savestate zip error: {}", zip_error_strerror(&ze)));

		return false;
	}

	return SaveState_UnzipFromZipObject(filename, zf.get(), error);
}

bool SaveState_UnzipFromBuffer(const u8* data, size_t size, Error* error)
{
	zip_error_t ze = {};
	zip_source_t* zs = zip_source_buffer_create(data, size, 0, &ze);
	zip_t* zf = nullptr;
	if (zs && !(zf = zip_open_from_source(zs, ZIP_RDONLY, &ze)))
	{
		// have to clean up source ourselves on open failure
		zip_source_free(zs);
		zs = nullptr;
	}
	if (!zf)
	{
		Error::SetString(error, fmt::format("Savestate zip error: {}", zip_error_strerror(&ze)));
		return false;
	}

	const bool result = SaveState_UnzipFromZipObject("<memory>", zf, error);
	zip_discard(zf);
	return result;
}

static bool SaveState_UnzipFromZipObject(const std::string& filename, zip_t* zfp, Error* error)
{
	// look for version and screenshot information in the zip stream:
	if (!CheckVersion(filename, zfp, error))
		return false;

	// check that all parts are included
	const s64 internal_index = CheckFileExistsInState(zfp, EntryFilename_InternalStructures, true);
	s64 entryIndices[std::size(SavestateEntries)];

	// Log any parts and pieces that are missing, and then generate an exception.
	bool allPresent = (internal_index >= 0);
	for (u32 i = 0; i < std::size(SavestateEntries); i++)
	{
		const bool required = SavestateEntries[i]->IsRequired();
		entryIndices[i] = CheckFileExistsInState(zfp, SavestateEntries[i]->GetFilename(), required);
		if (entryIndices[i] < 0 && required)
		{
			allPresent = false;
			break;
		}
	}
	if (!allPresent)
	{
		Error::SetString(error, "Some required components were not found or are incomplete.");
		return false;
	}

	PreLoadPrep();

	if (!LoadInternalStructuresState(zfp, internal_index, error))
	{
		if (!error->IsValid())
			Error::SetString(error, "Save state corruption in internal structures.");

		VMManager::Reset();
		return false;
	}

	for (u32 i = 0; i < std::size(SavestateEntries); ++i)
	{
		if (entryIndices[i] < 0)
		{
			SavestateEntries[i]->FreezeIn(nullptr);
			continue;
		}

		auto zff = zip_fopen_index_managed(zfp, entryIndices[i], 0);
		ZipStateEntryReader reader(zff.get());
		if (!zff || !SavestateEntries[i]->FreezeIn(&reader))
		{
			Error::SetString(error, fmt::format("Save state corruption in {}.", SavestateEntries[i]->GetFilename()));
			VMManager::Reset();
			return false;
		}
	}

	PostLoadPrep();
	return true;
}

void SaveState_ReportLoadErrorOSD(const std::string& message, std::optional<s32> slot, bool backup)
{
	std::string full_message;
	if (slot.has_value())
	{
		if (backup)
			full_message = fmt::format(
				TRANSLATE_FS("SaveState", "Failed to load state from backup slot {}: {}"), *slot, message);
		else
			full_message = fmt::format(
				TRANSLATE_FS("SaveState", "Failed to load state from slot {}: {}"), *slot, message);
	}
	else
	{
		full_message = fmt::format(TRANSLATE_FS("SaveState", "Failed to load state: {}"), message);
	}

	Host::AddIconOSDMessage("LoadState", ICON_FA_TRIANGLE_EXCLAMATION,
		full_message, Host::OSD_WARNING_DURATION);
}

void SaveState_ReportSaveErrorOSD(const std::string& message, std::optional<s32> slot)
{
	std::string full_message;
	if (slot.has_value())
		full_message = fmt::format(
			TRANSLATE_FS("SaveState", "Failed to save state to slot {}: {}"), *slot, message);
	else
		full_message = fmt::format(TRANSLATE_FS("SaveState", "Failed to save state: {}"), message);

	Host::AddIconOSDMessage("SaveState", ICON_FA_TRIANGLE_EXCLAMATION,
		full_message, Host::OSD_WARNING_DURATION);
}

// --------------------------------------------------------------------------------------
//  Raw states (libretro's retro_serialize)
// --------------------------------------------------------------------------------------
// The same entries as a state file, laid out one after the other with no zip around them:
// no CRC over the state, no zip directory, one copy into the caller's buffer. Runahead takes a
// state every frame, so this is the format retro_serialize writes. Layout: RawStateHeader, then
// per entry a RawStateEntry, its name and its data.
static constexpr u32 RAW_STATE_MAGIC = 0x57523250; // 'P2RW'

struct RawStateHeader
{
	u32 magic;
	u32 version; // g_SaveVersion
	u32 count;
	u32 reserved;
};

struct RawStateEntry
{
	u32 name_len;
	u32 reserved;
	u64 size;
};

// reused between states: allocating and zeroing 64 MB for each one took longer than the copy
static std::vector<u8> s_raw_state_buffer;

bool SaveState_SaveRaw(u8* dst, size_t capacity, size_t* written, Error* error)
{
	if (s_raw_state_buffer.size() < 1024 * 1024 * 64)
		s_raw_state_buffer.resize(1024 * 1024 * 64);

	memSavingState saveme(s_raw_state_buffer);
	struct Part { const char* name; size_t index, size; const u8* direct; };
	std::vector<Part> parts;
	parts.reserve(std::size(SavestateEntries) + 1);

	const size_t internals_start = saveme.GetCurrentPos();
	if (!saveme.FreezeBios() || !saveme.FreezeInternals(error))
	{
		if (error && !error->IsValid())
			Error::SetString(error, "FreezeInternals() failed");
		return false;
	}
	parts.push_back({EntryFilename_InternalStructures, internals_start, saveme.GetCurrentPos() - internals_start, nullptr});

	for (const std::unique_ptr<BaseSavestateEntry>& entry : SavestateEntries)
	{
		// memory blocks go straight into the frontend's buffer below, not through ours first
		const u8* direct;
		u32 direct_size;
		if (entry->RawSource(&direct, &direct_size))
		{
			parts.push_back({entry->GetFilename(), 0, direct ? direct_size : 0, direct});
			continue;
		}
		const size_t start = saveme.GetCurrentPos();
		if (!entry->FreezeOut(saveme))
		{
			Error::SetString(error, fmt::format("FreezeOut() failed for {}.", entry->GetFilename()));
			return false;
		}
		parts.push_back({entry->GetFilename(), start, saveme.GetCurrentPos() - start, nullptr});
	}

	size_t total = sizeof(RawStateHeader);
	for (const Part& p : parts)
		total += sizeof(RawStateEntry) + std::strlen(p.name) + p.size;
	if (total > capacity)
	{
		Error::SetString(error, fmt::format("The state needs {} bytes, {} are given.", total, capacity));
		return false;
	}

	const RawStateHeader header = {RAW_STATE_MAGIC, g_SaveVersion, static_cast<u32>(parts.size()), 0};
	u8* out = dst;
	std::memcpy(out, &header, sizeof(header));
	out += sizeof(header);
	for (const Part& p : parts)
	{
		const RawStateEntry e = {static_cast<u32>(std::strlen(p.name)), 0, p.size};
		std::memcpy(out, &e, sizeof(e));
		out += sizeof(e);
		std::memcpy(out, p.name, e.name_len);
		out += e.name_len;
		std::memcpy(out, p.direct ? p.direct : s_raw_state_buffer.data() + p.index, p.size);
		out += p.size;
	}
	*written = total;
	return true;
}

bool SaveState_IsRaw(const u8* data, size_t size)
{
	u32 magic;
	if (size < sizeof(RawStateHeader))
		return false;
	std::memcpy(&magic, data, sizeof(magic));
	return magic == RAW_STATE_MAGIC;
}

// where a raw load spends its time: one INFO line per 300 loads (for runahead, #83)
namespace
{
	struct RawLoadProfile
	{
		static constexpr u32 SLOTS = 3 + std::size(SavestateEntries);
		double total[SLOTS] = {};
		u32 count = 0;
		Common::Timer::Value last = 0;
		void Start() { last = Common::Timer::GetCurrentValue(); }
		void Mark(u32 slot)
		{
			const Common::Timer::Value now = Common::Timer::GetCurrentValue();
			total[slot] += Common::Timer::ConvertValueToMilliseconds(now - last);
			last = now;
		}
		void Done()
		{
			if (++count < 300)
				return;
			std::string line = fmt::format("raw load ms: prep {:.2f} internals {:.2f}", total[0] / count, total[1] / count);
			for (u32 i = 0; i < std::size(SavestateEntries); i++)
				line += fmt::format(" {} {:.2f}", SavestateEntries[i]->GetFilename(), total[2 + i] / count);
			line += fmt::format(" post {:.2f}", total[SLOTS - 1] / count);
			INFO_LOG("{}", line);
			*this = RawLoadProfile();
		}
	};
	RawLoadProfile s_raw_load_profile;
}

// Runahead loads keep the compiled code: memory that holds code is written page by page, and only
// pages whose contents differ are written, their code cleared first.
static void LoadEeRamKeepingCode(const u8* src, size_t size)
{
	size = std::min<size_t>(size, Ps2MemSize::ExposedRam);
	for (size_t off = 0; off < size; off += __pagesize)
	{
		const size_t n = std::min<size_t>(__pagesize, size - off);
		if (std::memcmp(eeMem->Main + off, src + off, n) == 0)
			continue;
		mmap_PrepareRamPageOverwrite(static_cast<uint>(off));
		std::memcpy(eeMem->Main + off, src + off, n);
	}
}

static void LoadIopRamKeepingCode(const u8* src, size_t size)
{
	size = std::min<size_t>(size, Ps2MemSize::ExposedIopRam);
	for (size_t off = 0; off < size; off += __pagesize)
	{
		const size_t n = std::min<size_t>(__pagesize, size - off);
		if (std::memcmp(iopMem->Main + off, src + off, n) == 0)
			continue;
		std::memcpy(iopMem->Main + off, src + off, n);
		psxCpu->Clear(static_cast<u32>(off), static_cast<u32>(n / 4));
	}
}

static void LoadVuMicroKeepingCode(int vu, const u8* src, size_t size)
{
	u8* micro = vuRegs[vu].Micro;
	const size_t cap = vu ? VU1_PROGSIZE : VU0_PROGSIZE;
	size = std::min(size, cap);
	if (std::memcmp(micro, src, size) == 0)
		return;
	std::memcpy(micro, src, size);
	(vu ? CpuVU1 : CpuVU0)->Clear(0, static_cast<u32>(cap));
}

bool SaveState_LoadRaw(const u8* data, size_t size, Error* error, bool keep_code)
{
	RawStateHeader header;
	if (size < sizeof(header))
		return false;
	std::memcpy(&header, data, sizeof(header));
	if (header.magic != RAW_STATE_MAGIC)
	{
		Error::SetString(error, "Not a raw state.");
		return false;
	}
	if (header.version > g_SaveVersion || (header.version >> 16) != (g_SaveVersion >> 16))
	{
		Error::SetString(error, fmt::format("The state is of savestate version {:x}, this core reads {:x}.",
			header.version, g_SaveVersion));
		return false;
	}

	// find every part before anything is overwritten: a cut-off state leaves the machine as it is
	struct Part { const u8* data; size_t size; };
	std::optional<Part> internals;
	std::optional<Part> parts[std::size(SavestateEntries)];
	size_t pos = sizeof(header);
	for (u32 n = 0; n < header.count; n++)
	{
		RawStateEntry e;
		if (size - pos < sizeof(e))
			break;
		std::memcpy(&e, data + pos, sizeof(e));
		pos += sizeof(e);
		if (size - pos < e.name_len || size - pos - e.name_len < e.size)
		{
			Error::SetString(error, "The state is cut off.");
			return false;
		}
		const std::string_view name(reinterpret_cast<const char*>(data + pos), e.name_len);
		pos += e.name_len;
		const Part part = {data + pos, static_cast<size_t>(e.size)};
		pos += e.size;
		if (name == EntryFilename_InternalStructures)
			internals = part;
		for (u32 i = 0; i < std::size(SavestateEntries); i++)
			if (name == SavestateEntries[i]->GetFilename())
				parts[i] = part;
	}
	if (!internals.has_value())
	{
		Error::SetString(error, "The state has no internal structures.");
		return false;
	}
	for (u32 i = 0; i < std::size(SavestateEntries); i++)
	{
		if (!parts[i].has_value() && SavestateEntries[i]->IsRequired())
		{
			Error::SetString(error, fmt::format("The state has no {}.", SavestateEntries[i]->GetFilename()));
			return false;
		}
	}

	RawLoadProfile& prof = s_raw_load_profile;
	prof.Start();
	if (keep_code)
	{
		// PreLoadPrep without throwing away the compiled code and the page tracking
		if (THREAD_VU1)
			vu1Thread.WaitVU();
		MTGS::WaitGS(false);
		std::memcpy(s_tlb_backup, tlb, sizeof(s_tlb_backup));
	}
	else
		PreLoadPrep();
	prof.Mark(0);

	{
		const std::vector<u8> buffer(internals->data, internals->data + internals->size);
		memLoadingState state(buffer);
		if (!state.FreezeBios() || !state.FreezeInternals(error))
		{
			if (error && !error->IsValid())
				Error::SetString(error, "Save state corruption in internal structures.");
			VMManager::Reset();
			return false;
		}
	}
	prof.Mark(1);

	GSRunaheadLoad = keep_code;
	struct GSRunaheadReset { ~GSRunaheadReset() { GSRunaheadLoad = false; } } gs_runahead_reset;
	for (u32 i = 0; i < std::size(SavestateEntries); ++i)
	{
		if (!parts[i].has_value())
		{
			SavestateEntries[i]->FreezeIn(nullptr);
			prof.Mark(2 + i);
			continue;
		}
		if (keep_code)
		{
			const std::string_view name = SavestateEntries[i]->GetFilename();
			const int which = name == "eeMemory.bin" ? 0 : name == "iopMemory.bin" ? 1 :
							  name == "vu0MicroMem.bin" ? 2 : name == "vu1MicroMem.bin" ? 3 : -1;
			if (which >= 0)
			{
				if (which == 0)
					LoadEeRamKeepingCode(parts[i]->data, parts[i]->size);
				else if (which == 1)
					LoadIopRamKeepingCode(parts[i]->data, parts[i]->size);
				else
					LoadVuMicroKeepingCode(which - 2, parts[i]->data, parts[i]->size);
				prof.Mark(2 + i);
				continue;
			}
		}
		MemoryStateEntryReader reader(parts[i]->data, parts[i]->size);
		if (!SavestateEntries[i]->FreezeIn(&reader))
		{
			Error::SetString(error, fmt::format("Save state corruption in {}.", SavestateEntries[i]->GetFilename()));
			VMManager::Reset();
			return false;
		}
		prof.Mark(2 + i);
	}

	s_keep_code_load = keep_code;
	PostLoadPrep();
	s_keep_code_load = false;
	prof.Mark(RawLoadProfile::SLOTS - 1);
	prof.Done();
	return true;
}
