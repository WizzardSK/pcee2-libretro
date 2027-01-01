// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// PCSX2 libretro core frontend.
//
// Threading model:
//  - retro_load_game() spawns a dedicated CPU thread which runs the usual
//    VMManager::Execute() loop (same shape as upstream pcsx2-gsrunner's CPUThreadMain).
//  - Host::PumpMessagesOnCPUThread() is invoked by the core once per emulated
//    frame (at CPU vsync). We use it as the pacing point: the CPU thread grabs
//    the presented frame into a buffer, signals retro_run(), then blocks until
//    the frontend asks for the next frame.
//  - retro_run() hands one "run token" to the CPU thread, waits (with timeout,
//    so slow boots don't freeze the frontend) for the frame, and uploads it.
//
// v1 scope: software renderer + MTGS::SaveMemorySnapshot readback,
// null audio output, no pad input, no savestates. Enough to boot and render.

#include <algorithm>
#include <ctime>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "common/Assertions.h"
#ifdef __SWITCH2__
#include "common/Switch2/NXJit.h"
#endif
#include "common/Console.h"
#include "common/CrashHandler.h"
#include "common/Error.h"
#include "common/Timer.h"
#include "common/HostSys.h"
#include "common/FileSystem.h"
#include "common/Image.h"
#include "common/MemorySettingsInterface.h"
#include "common/Path.h"
#include "common/ProgressCallback.h"
#include "common/SettingsWrapper.h"
#include "common/StringUtil.h"
#include "common/WindowInfo.h"

#include "EmbeddedResources.h"
#include "pcsx2/Achievements.h"
#include "pcsx2/CDVD/CDVDcommon.h"
#include "pcsx2/Config.h"
#include "pcsx2/GS.h"
#include "pcsx2/GS/GS.h"
#include "pcsx2/GS/GSExtra.h"
#include "pcsx2/GS/Renderers/Common/GSRenderer.h"
#include "pcsx2/GS/Renderers/HW/GSTextureReplacements.h"
#include "pcsx2/Host/AudioStream.h"
#include "pcsx2/SIO/Pad/PadDualshock2.h"
#include "pcsx2/SPU2/spu2.h"
#include "pcsx2/Host.h"
#include "pcsx2/INISettingsInterface.h"
#include "pcsx2/ImGui/FullscreenUI.h"
#include "pcsx2/ImGui/ImGuiFullscreen.h"
#include "pcsx2/ImGui/ImGuiManager.h"
#include "pcsx2/Input/InputManager.h"
#include "pcsx2/GS/Renderers/Common/GSLibretro.h"
#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
#include "pcsx2/GS/Renderers/Metal/MetalGL.h"
#endif
#ifdef ENABLE_VULKAN
#include "pcsx2/GS/Renderers/Vulkan/GSDeviceVK.h"
#include "pcsx2/GS/Renderers/Vulkan/VKLibretro.h"
#include "pcsx2/GS/Renderers/Vulkan/VKLoader.h"
#ifdef HAVE_PARALLEL_GS
#include "pcsx2/GS/Renderers/parallel-gs/GSParallelGS.h"
#endif
#endif
#ifdef ENABLE_OPENGL
#include "pcsx2/GS/Renderers/OpenGL/GLLibretro.h"
#include "pcsx2/GS/Renderers/OpenGL/GSDeviceOGL.h"
#include "glad/gl.h"
#endif
#include "pcsx2/MTGS.h"
#include "pcsx2/MTVU.h"
#include "pcsx2/MemoryTypes.h"
#include "pcsx2/SIO/Pad/Pad.h"
#include "pcsx2/SaveState.h"
#include "pcsx2/USB/USB.h"
#include "pcsx2/VMManager.h"
#include "pcsx2/Common.h"
#include "pcsx2/DEV9/ACJV.h"
#include "pcsx2/Input/InputManager.h"
#include "pcsx2/ps2/BiosTools.h"

#include "svnrev.h"

#include "libretro.h"
#ifdef ENABLE_VULKAN
#include "libretro_vulkan.h"
#endif
#include "LibretroVFS.h"
#include "libretro_core_options.h"

#include "fmt/format.h"

namespace LibretroHost
{
	// libretro callbacks
	static retro_environment_t s_environ_cb;
	static retro_video_refresh_t s_video_cb;
	static retro_audio_sample_batch_t s_audio_batch_cb;
	static retro_input_poll_t s_input_poll_cb;
	static retro_input_state_t s_input_state_cb;
	static retro_log_printf_t s_log_cb;

	// configuration
	static MemorySettingsInterface s_settings_interface;
	static std::string s_system_dir;

	// Memory cards (#76): in <saves>/pcsx2/memcards, with the frontend's other
	// save files, or, with the option Memory Card Folder set to System, in
	// <system>/pcsx2/memcards, where earlier builds kept them and where a
	// player may share them with other software. When the chosen folder has
	// no card and the other one has, the cards are copied over, never moved:
	// the other folder keeps its own.
	static bool HasMemoryCards(const std::string& dir)
	{
		FileSystem::FindResultsArray files;
		FileSystem::FindFiles(dir.c_str(), "*.ps2", FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_FOLDERS, &files);
		return !files.empty();
	}

	static std::string SystemMemcardsDirectory()
	{
		const char* system_dir = nullptr;
		if (s_environ_cb && s_environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) && system_dir)
			return Path::Combine(Path::Combine(system_dir, "pcsx2"), "memcards");
		return {};
	}

	static std::string SavesMemcardsDirectory()
	{
		const char* save_dir = nullptr;
		if (s_environ_cb && s_environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &save_dir) && save_dir && *save_dir)
			return Path::Combine(Path::Combine(save_dir, "pcsx2"), "memcards");
		return {};
	}

	// whether the core options are registered: before that RetroArch has no
	// value for the option (and logs it as an error), so Saves is taken
	static bool s_core_options_set = false;

	// the folder the option chooses (first) and the other one (second)
	static std::pair<std::string, std::string> MemcardsFolders()
	{
		retro_variable var = {"pcsx2_memcard_folder", nullptr};
		const bool system = s_core_options_set && s_environ_cb &&
							s_environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value &&
							std::strcmp(var.value, "system") == 0;
		std::string sys = SystemMemcardsDirectory(), saves = SavesMemcardsDirectory();
		if (saves.empty())
			return {sys, {}};
		return system ? std::make_pair(sys, saves) : std::make_pair(saves, sys);
	}

	static std::string MemcardsDirectory()
	{
		const auto [dir, other] = MemcardsFolders();
		// the copy failed: the cards are still only in the other folder
		if (!other.empty() && dir != other && !HasMemoryCards(dir) && HasMemoryCards(other))
			return other;
		return dir;
	}

	// a card file, or a folder card with everything in it
	static bool CopyCardPath(const std::string& from, const std::string& to, Error* error)
	{
		FILESYSTEM_STAT_DATA sd;
		if (!FileSystem::StatFile(from.c_str(), &sd))
			return false;
		if (!(sd.Attributes & FILESYSTEM_FILE_ATTRIBUTE_DIRECTORY))
			return FileSystem::CopyFilePath(from.c_str(), to.c_str(), false);
		if (!FileSystem::CreateDirectoryPath(to.c_str(), false, error))
			return false;
		FileSystem::FindResultsArray files;
		FileSystem::FindFiles(from.c_str(), "*", FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_FOLDERS | FILESYSTEM_FIND_HIDDEN_FILES, &files);
		for (const FILESYSTEM_FIND_DATA& fd : files)
		{
			if (!CopyCardPath(fd.FileName, Path::Combine(to, Path::GetFileName(fd.FileName)), error))
				return false;
		}
		return true;
	}

	// Copies the cards to the chosen folder when it has none and the other
	// folder has some; if one cannot be copied, what was copied is removed
	// again and the core keeps using the other folder.
	static void CopyMemoryCards()
	{
		const auto [dir, other] = MemcardsFolders();
		if (other.empty() || dir == other || HasMemoryCards(dir) || !HasMemoryCards(other))
			return;
		if (!FileSystem::EnsureDirectoryExists(dir.c_str(), true))
		{
			Console.WarningFmt("Memory cards stay in '{}': cannot create '{}'.", other, dir);
			return;
		}
		FileSystem::FindResultsArray files;
		FileSystem::FindFiles(other.c_str(), "*", FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_FOLDERS, &files);
		std::vector<std::string> copied;
		for (const FILESYSTEM_FIND_DATA& fd : files)
		{
			const std::string to = Path::Combine(dir, Path::GetFileName(fd.FileName));
			if (FileSystem::FileExists(to.c_str()) || FileSystem::DirectoryExists(to.c_str()))
				continue;
			Error error;
			const bool ok = CopyCardPath(fd.FileName, to, &error);
			copied.push_back(to);
			if (!ok)
			{
				Console.WarningFmt("Memory cards: cannot copy '{}' to '{}': {}", fd.FileName, to, error.GetDescription());
				for (const std::string& c : copied)
				{
					if (FileSystem::DirectoryExists(c.c_str()))
						FileSystem::RecursiveDeleteDirectory(c.c_str());
					else
						FileSystem::DeleteFilePath(c.c_str());
				}
				return;
			}
		}
		Console.WriteLnFmt("Memory cards copied from '{}' to '{}'.", other, dir);
	}

	// CPU thread management. The thread persists across game sessions (like
	// the Qt frontend's EmuThread) because VMManager::Internal::
	// CPUThreadInitialize may only run once per process (page fault handler,
	// COM init, ...). Games are booted in a request loop.
	static std::thread s_cpu_thread;
	static std::atomic_bool s_running{false};
	static VMBootParameters s_boot_params;
	// the content is a Namco System 246/256 game (.acgame)
	static bool s_arcade_content = false;
	static std::mutex s_session_mutex;
	static std::condition_variable s_session_cv;
	static bool s_boot_requested = false;
	static bool s_exit_requested = false;
	static bool s_session_active = false;

	// Disc list behind the libretro disk control interface. Holds one entry for
	// ordinary content and one per line for an m3u playlist; path is what the
	// frontend is shown, boot_path what CDVD opens (a cue resolves to the file
	// its data track lives in).
	struct DiscImage
	{
		std::string path;
		std::string boot_path;
	};
	static std::vector<DiscImage> s_discs;
	static unsigned s_disc_index = 0;
	static bool s_disc_ejected = false;
	// Remembered across loads by the frontend, so a multi-disc game resumes on
	// the disc it was left on.
	static unsigned s_disc_initial_index = 0;
	static std::string s_disc_initial_path;

	// frame pacing: retro_run() posts a run token, CPU thread posts frame-done.
	// Tokens are numbered, and retro_run() waits for the frame of the token it
	// posted, not for any frame done. The CPU thread finishes its first frame
	// after boot without a token, and a frame still running when a wait timed
	// out finishes after it; a plain "frame done" flag took either for the
	// next run's frame, and from then on every run handed over the frame of
	// the run before it while its own ran after it returned - a frame more
	// input lag than standalone (issue #62).
	static std::mutex s_frame_mutex;
	static std::condition_variable s_frame_cv;
	static bool s_run_token = false;
	// Frame Handover core option: hand over the frame finished before rather
	// than wait for the one of this call's input (see retro_run)
	static std::atomic_bool s_previous_frame{false};
	static u64 s_run_seq = 0;   // tokens retro_run() has posted
	static u64 s_taken_seq = 0; // the token the CPU thread is running a frame for
	static u64 s_done_seq = 0;  // the token whose frame the CPU thread finished last
	static bool s_session_ended = false; // the CPU thread left the session
	static std::string s_boot_error; // transferred to retro_run under s_frame_mutex

	// Frames the GS dropped as duplicates (see GSSetDuplicateFrameCallback),
	// counted on the GS thread so retro_run()'s wait_for_gs loop can stop
	// waiting immediately when the GS has no frame to publish.
	static std::atomic<u64> s_duplicate_frames{0};

	// Whether the VM paces itself (see the frame limiter core option).
	static std::atomic<bool> s_internal_limiter{false};

	// frame buffer handed from CPU thread to retro_run (guarded by s_frame_mutex)
	static std::vector<u32> s_frame_pixels;
	static u32 s_frame_width = 0;
	static u32 s_frame_height = 0;
	// ... and which readback retro_run() last presented, so it can tell a
	// waiting frame from an already-shown one (the HW paths have their own
	// serials, see VKLibretro/GLLibretro::HasFrame).
	static u64 s_frame_serial = 0;
	static u64 s_frame_serial_seen = 0;

	// Zero-copy HW-render present paths: instead of the GPU->CPU readback above,
	// the GS renders into something the frontend can read directly.
	//  - Vulkan (ported from yaps2): the GS shares the frontend's VkDevice
	//    through context negotiation and hands the rendered VkImage straight
	//    over via set_image.
	//  - OpenGL: the GS thread renders in a context sharing the frontend's
	//    objects, and retro_run blits the finished texture into the frontend's
	//    framebuffer (see GLLibretro).
	// Selected at retro_load_game from the renderer option; the readback path
	// stays as the fallback (software renderer, frontend refuses HW render, the
	// frontend's GL context can't be shared, or the PCEE2_READBACK=1 env
	// override for A/B testing).
	enum class HWRender
	{
		None,
		Vulkan,
		OpenGL,
	};
	static HWRender s_hw_render = HWRender::None;
	static bool HWRenderActive() { return s_hw_render != HWRender::None; }
	// The paraLLEl-GS renderer: on the Vulkan path, with a device of its own
	// that the frontend creates through paraLLEl-GS's negotiation interface
	// rather than this file's. Chosen at retro_load_game like the API, and
	// like it, fixed for the session.
	static bool s_parallel_gs = false;
	// Metal owns its device in both modes. The GL context, when requested,
	// is only a destination for the final image on the frontend thread.
	static bool s_metal_device = false;
#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
	static retro_hw_render_callback s_metal_gl = {};
	static bool s_metal_draw_failed = false;
#endif
	// Set by the frontend's context_reset once the retro_hw_render_interface is
	// available; the CPU thread parks on it before booting the VM so GSDeviceVK
	// adopts the shared instance during negotiation rather than creating its own.
	static std::atomic<bool> s_context_ready{false};
	// Raised once CPUThreadInitialize() has run, so the frontend's negotiation
	// callback (which opens MTGS) doesn't race the CPU-thread global setup.
	static std::atomic<bool> s_cpu_thread_initialized{false};
#ifdef ENABLE_OPENGL
	// The GL render callback outlives retro_load_game: retro_run calls
	// get_current_framebuffer() through it on every presented frame.
	static struct retro_hw_render_callback s_gl_hw_render = {};
	// Read framebuffer used to blit the GS's texture into the frontend's, on
	// the frontend's thread. FBOs are not shared between contexts, so this one
	// belongs to the frontend's context and dies with it.
	static GLuint s_gl_present_fbo = 0;
	// Set once a frontend GL context has been captured, so a second
	// context_reset can be told apart from the first: the second means the
	// frontend threw its context away and everything the GS built is orphaned.
	static bool s_gl_context_seen = false;
	// Raised by context_reset when that has happened, and acted on by
	// retro_run. See OnGLContextReset for why it cannot be acted on in place.
	static std::atomic<bool> s_gl_needs_reopen{false};
#endif

	// Last geometry announced to the frontend on a HW-render path. The aspect is
	// part of it: a widescreen patch or a 480p switch can change the shape of
	// the picture without moving the native resolution at all.
	static u32 s_hw_geom_width = 0;
	static u32 s_hw_geom_height = 0;
	static float s_hw_geom_aspect = 0.0f;

	// Size the last real HW frame was handed over at. A duplicate frame has to
	// repeat it: the frontend reads the size from the video callback on every
	// frame, and a number that disagrees with the frame before it is a resize
	// as far as it is concerned.
	static u32 s_hw_last_width = 0;
	static u32 s_hw_last_height = 0;

	// HW-render counterpart of "s_frame_width != 0": the readback callback that
	// used to set s_frame_width isn't wired in HW mode, so UpdateInput's
	// VM-is-up gate needs this instead. Only touched on the retro_run thread.
	static bool s_hw_frame_seen = false;

	// deferred work queue for Host::RunOnCPUThread
	struct CPUWork
	{
		std::function<void()> function;
		bool* done; // For a blocking call, protected by s_cpu_work_mutex until completion or cancellation.
	};
	static std::mutex s_cpu_work_mutex;
	static std::condition_variable s_cpu_work_completed;
	static std::deque<CPUWork> s_cpu_work;
	static std::atomic_bool s_cpu_work_pending{false};
	static thread_local bool s_is_cpu_thread = false;

	static constexpr u32 DEFAULT_WIDTH = 640;
	static constexpr u32 DEFAULT_HEIGHT = 480;
	static constexpr u32 MAX_WIDTH = DEFAULT_WIDTH * GSLibretro::kMaxUpscale;
	// PAL games can render 512 lines even when we report 480 at startup.
	static constexpr u32 MAX_HEIGHT = GSLibretro::kMaxCanvasHeight;

	// current output (readback) resolution; follows the upscale option
	static std::atomic<u32> s_out_width{DEFAULT_WIDTH};
	static std::atomic<u32> s_out_height{DEFAULT_HEIGHT};

	// core option state
	static std::vector<std::string> s_bios_names; // backing storage for option values
	static std::vector<std::string> s_memcard_names; // backing storage for option values
	static u32 s_opt_upscale = 1;
	// Lightgun Crosshair: "disabled" or the colour PCSX2's cursor takes; and
	// whether the arcade light gun games' crosshairs are set up for this
	// content (-1 not yet, 0 off, 1 on)
	static std::string s_opt_lightgun_crosshair = "disabled";
	static int s_arcade_crosshair = -1;

	// libretro port -> PCSX2 pad index (see sioConvertPadToPortAndSlot: 0=1A,
	// 1=2A, 2..4=1B..1D, 5..7=2B..2D), built from the multitap option
	static std::vector<u32> s_pad_map = {0, 1};

	// GunCon2 lightguns on USB ports (bit 0 = USB1, bit 1 = USB2)
	static u32 s_lightgun_mask = 0;

	// USB mice (PCSX2's HID mouse) on USB ports, same bits; a port with a gun
	// keeps the gun. The buttons last sent, as the device queues every event.
	static u32 s_mouse_mask = 0;
	static std::array<u32, 2> s_mouse_buttons = {};

	// rumble: written by the InputManager callback (CPU thread), consumed in
	// retro_run; packed as (large << 16) | small, each 0..65535
	static std::array<std::atomic<u32>, 8> s_pad_rumble;
	static bool s_rumble_enabled = true;
	// the buttons that press the DualShock 2's ANALOG button (#75):
	// 0 none, 1 L3 + R3, 2 L1 + R1 + Select, 3 L1 + R1 + Start
	static int s_analog_combo = 1;
	static retro_rumble_interface s_rumble_interface = {};

	static void PadVibrationCallback(u32 pad_index, float large_motor, float small_motor)
	{
		if (pad_index >= s_pad_rumble.size())
			return;
		const u32 large = static_cast<u32>(std::clamp(large_motor, 0.0f, 1.0f) * 65535.0f);
		const u32 small = static_cast<u32>(std::clamp(small_motor, 0.0f, 1.0f) * 65535.0f);
		s_pad_rumble[pad_index].store((large << 16) | small, std::memory_order_relaxed);
	}
	static constexpr u32 SAMPLE_RATE = 48000;
	static constexpr u32 MAX_AUDIO_FRAMES_PER_RUN = 2048;

	// What the frontend last said about its audio buffer. A write into a full
	// one blocks until something drains it, and a frontend whose audio device
	// is not running - a menu is open, the VM is paused - drains nothing, so
	// that write does not return and retro_run never does either. The CPU
	// thread is then parked waiting for a frame token the main thread cannot
	// give it, which is the deadlock in issue #36.
	//
	// Registering this is what lets the core see that coming: at a high
	// occupancy it hands over nothing that frame rather than risk the block.
	// The frontend repeats the last buffer, which is audible as a moment of
	// stutter and is a great deal better than a hang.
	static std::atomic_bool s_audio_status_known{false};
	static std::atomic<unsigned> s_audio_occupancy{0};

	// VM timing reported to the frontend (PAL games run at 50Hz, PSX mode at
	// 44.1kHz); updated from the CPU/audio-factory threads, consumed in retro_run
	static std::atomic<u32> s_vm_fps_bits{0};
	static std::atomic<u32> s_audio_sample_rate{SAMPLE_RATE};

	// set once the frontend has been given the EE memory map for this session
	static bool s_memory_map_sent = false;

	// display aspect ratio reported to the frontend (bit_cast'd float); follows
	// the aspect option / widescreen patches
	static std::atomic<u32> s_aspect_bits{0};

	// SPU2 output stream that the frontend pulls samples from in retro_run().
	// Reads happen while the CPU thread is parked in PumpMessagesOnCPUThread(),
	// and the ring buffer itself is SPSC-atomic, so no locking is needed for
	// steady-state reads/writes against a live stream object.
	//
	// That assumption breaks around VMManager::Reset(): SPU2::CreateOutputStream()
	// (called from hwReset() by way of SPU2::Reset() -> UpdateSampleRate(), or
	// via ApplySettings()) does `s_output_stream.reset()` then constructs a
	// brand new stream, and s_audio_stream is just an observer of whichever
	// object SPU2 currently owns - it isn't updated until the new stream's
	// constructor runs. Between those two points the old AudioStream is fully
	// destroyed while s_audio_stream still points at it. retro_run() keeps
	// getting called on its own schedule the whole time (nothing about
	// retro_reset() pauses it), so OutputAudio() can - and did - dereference
	// a freed stream via s_audio_stream mid-teardown. s_audio_stream_mutex
	// closes that window: OutputAudio() holds it only for the quick
	// PullFrames() call, and retro_reset() holds it for the full
	// VMManager::Reset(), so the two can never overlap regardless of which
	// thread ends up calling what.
	//
	// The stream is also rebuilt while a game runs: SPU2::UpdateSampleRate()
	// makes a new one when the console's sample rate changes, which a Namco
	// System 256 game does as it boots (its faster IOP clock takes the rate
	// from 48000 to 64000 Hz). That happens on the CPU thread while retro_run()
	// may be pulling from the old stream, so the stream itself takes this lock
	// to take its place and to leave it (#73: a division by zero here, fitting a
	// read of the dying stream, whose buffer size is already 0). Recursive, as VMManager::Reset() holds it on the CPU thread while
	// the stream is rebuilt inside it.
	static std::recursive_mutex s_audio_stream_mutex;

	class LibretroAudioStream final : public AudioStream
	{
	public:
		LibretroAudioStream(u32 sample_rate, const AudioStreamParameters& parameters)
			: AudioStream(sample_rate, parameters)
		{
		}

		~LibretroAudioStream() override;

		void Initialize()
		{
			BaseInitialize(&StereoSampleReaderImpl, false);
		}

		u32 PullFrames(SampleType* dest, u32 max_frames)
		{
			const u32 frames = std::min(GetBufferedFramesRelaxed(), max_frames);
			if (frames > 0)
				ReadFrames(dest, frames);
			return frames;
		}
	};

	// observer only; the stream is owned by SPU2 (s_output_stream)
	static LibretroAudioStream* s_audio_stream = nullptr;
	static std::atomic<u64> s_audio_frames_output{0};

	// Before the base class empties the buffer: retro_run() no longer finds
	// this stream once it is going
	LibretroAudioStream::~LibretroAudioStream()
	{
		std::unique_lock lock(s_audio_stream_mutex);
		if (s_audio_stream == this)
			s_audio_stream = nullptr;
	}
	// Audio frames owed to the frontend, fractions included: one emulated
	// frame's worth (sample rate / the VM's frame rate) is added per
	// OutputAudio() call. retro_run()'s thread only.
	static double s_audio_owed = 0.0;

	// Runs on the GS thread once per vsync with the previous frame's pixels
	// (see GSSetFramebufferReadback). Swizzles RGBA -> XRGB8888 into the
	// buffer retro_run() presents.
	static void FramebufferReadbackCallback(const u32* pixels, u32 pitch_px, u32 width, u32 height)
	{
		std::unique_lock lock(s_frame_mutex);
		s_frame_pixels.resize(static_cast<size_t>(width) * height);
		for (u32 y = 0; y < height; y++)
		{
			const u32* src = pixels + static_cast<size_t>(y) * pitch_px;
			u32* dst = s_frame_pixels.data() + static_cast<size_t>(y) * width;
			for (u32 x = 0; x < width; x++)
			{
				const u32 px = src[x];
				dst[x] = (px & 0xFF00FF00u) | ((px & 0xFFu) << 16) | ((px >> 16) & 0xFFu);
			}
		}
		// The lightgun crosshair: this frame had no ImGui pass to draw it
		ImGuiManager::BlendSoftwareCursors(s_frame_pixels.data(), width, height);
		s_frame_width = width;
		s_frame_height = height;
		s_frame_serial++;
	}

	// Runs on the GS thread whenever SkipDuplicateFrames drops a vsync, i.e.
	// whenever there will be no frame for retro_run() to present.
	static void DuplicateFrameCallback()
	{
		s_duplicate_frames.fetch_add(1, std::memory_order_release);
	}

	static std::unique_ptr<AudioStream> CreateLibretroAudioStream(u32 sample_rate, const AudioStreamParameters& parameters)
	{
		std::unique_ptr<LibretroAudioStream> stream = std::make_unique<LibretroAudioStream>(sample_rate, parameters);
		stream->Initialize();
		std::unique_lock lock(s_audio_stream_mutex);
		s_audio_stream = stream.get();
		s_audio_sample_rate.store(sample_rate, std::memory_order_release);
		return stream;
	}

	static bool InitializeConfig(const char* content);
	static void SettingsOverride();
	static void CPUThreadMain();
	static void DrainCPUWork();
	static void RegisterCoreOptions();
	static void ReadCoreOptions(bool startup);

	// Forward PCSX2's log to the frontend's log interface. Keeps Windows from
	// popping up a console window, and the messages land in RetroArch's log.
	static void HostLogCallback(LOGLEVEL level, ConsoleColors color, std::string_view message)
	{
		if (!s_log_cb)
		{
			std::fprintf(stderr, "%.*s\n", static_cast<int>(message.size()), message.data());
			return;
		}

		retro_log_level rl = RETRO_LOG_INFO;
		if (level == LOGLEVEL_ERROR)
			rl = RETRO_LOG_ERROR;
		else if (level == LOGLEVEL_WARNING)
			rl = RETRO_LOG_WARN;
		else if (level >= LOGLEVEL_DEV)
			rl = RETRO_LOG_DEBUG;
		s_log_cb(rl, "[PCSX2] %.*s\n", static_cast<int>(message.size()), message.data());
	}
} // namespace LibretroHost

using namespace LibretroHost;

#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
void MetalGL::Publish(GSTexture* source, const GSVector4& uv, u32 width, u32 height, Filter filter)
{
	std::unique_lock lock(s_frame_mutex);
	s_metal_draw_failed = !Draw(source, uv, width, height, filter);
	s_frame_width = width;
	s_frame_height = height;
	s_frame_serial++;
}

static bool RequestMetalGL()
{
	s_metal_gl = {};
	s_metal_gl.context_type = RETRO_HW_CONTEXT_OPENGL_CORE;
	s_metal_gl.version_major = 3;
	s_metal_gl.version_minor = 2;
	s_metal_gl.bottom_left_origin = true;
	s_metal_gl.context_reset = MetalGL::ResetContext;
	s_metal_gl.context_destroy = MetalGL::DestroyContext;
	if (!s_environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &s_metal_gl) || !s_metal_gl.get_current_framebuffer)
	{
		Console.Error("Metal shared presentation needs an OpenGL core frontend.");
		return false;
	}
	s_metal_draw_failed = false;
	MetalGL::Active = true;
	return true;
}
#endif

#ifdef HAVE_PARALLEL_GS
void PGSLibretro::Log(int level, const char* text)
{
	if (!s_log_cb)
		return;
	const retro_log_level rl = (level >= RETRO_LOG_DEBUG && level <= RETRO_LOG_ERROR) ?
		static_cast<retro_log_level>(level) : RETRO_LOG_DEBUG;
	s_log_cb(rl, "[paraLLEl-GS] %s", text);
}

float PGSLibretro::AspectRatio()
{
	const u32 aspect_bits = s_aspect_bits.load(std::memory_order_acquire);
	return aspect_bits ? std::bit_cast<float>(aspect_bits) : (4.0f / 3.0f);
}

void PGSLibretro::SetDisplay(float aspect, u32 width, u32 height)
{
	// What GSRenderer reports for the other renderers, for SyncHWRenderGeometry
	GSLibretro::DisplayAspect.store(aspect, std::memory_order_release);
	GSLibretro::NativeSize.store((static_cast<u64>(std::max<u32>(width, 1)) << 32) | std::max<u32>(height, 1),
		std::memory_order_release);
}
#endif

// Which API the GS is allowed to build a device on. Called by GS.cpp for any
// renderer that does not name one itself - which is the software renderer, the
// only one that draws into memory and presents through whatever device happens
// to be open.
//
// In a core that is not the platform's choice. The frontend negotiates the
// context once, when the content loads, and nothing can change it under a
// running session, so the answer is the API of that context. Without this the
// GS asks GSUtil::GetPreferredRenderer() instead, and selecting Software on
// macOS tore down a live Vulkan device to build a Metal one with no window
// behind it; the reopen fails, the restore of the old config fails with it, and
// pxFailRel takes the process down. See issue #42.
RenderAPI LibretroGetRenderAPI()
{
	switch (s_hw_render)
	{
		case HWRender::Vulkan:
			return RenderAPI::Vulkan;
		case HWRender::OpenGL:
			return RenderAPI::OpenGL;
		default:
			break;
	}
#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
	if (s_metal_device)
		return RenderAPI::Metal;
#endif
	// No frontend context: this is the readback path, which still opens a
	// device to present and run ImGui through. It has to be one this core was
	// built with rather than whatever the host would pick for a desktop
	// application - on macOS that is Metal, which is not built here at all when
	// the target is iOS or tvOS.
#if defined(ENABLE_VULKAN)
	return RenderAPI::Vulkan;
#elif defined(ENABLE_OPENGL)
	return RenderAPI::OpenGL;
#else
	return RenderAPI::None;
#endif
}

// Tears the core down when the process exits or the library is unloaded:
// stops the persistent CPU thread (running VMManager's CPU-thread shutdown on
// it), and removes the process-wide page fault handler. Registered via
// atexit() from retro_init, which makes it run BEFORE any of this library's
// static destructors (atexit/destructor handlers execute in reverse
// registration order, and retro_init runs after all static initializers) —
// MTGS's global thread object asserts if it's still alive at destruction.
static void ShutdownCoreAtExit()
{
	if (s_cpu_thread.joinable())
	{
		{
			std::unique_lock lock(s_session_mutex);
			s_exit_requested = true;
		}
		s_session_cv.notify_all();

		// An active session may be parked waiting for the frontend's next
		// run token. At process exit, no further retro_run() call will arrive.
		// Break the pacing handshake before joining, as retro_deinit() does.
		s_running.store(false, std::memory_order_release);
		if (VMManager::HasValidVM())
			VMManager::SetState(VMState::Stopping);
		{
			std::unique_lock lock(s_frame_mutex);
			s_run_token = true;
		}
		s_frame_cv.notify_all();
		s_cpu_thread.join();
	}

	PageFaultHandler::Uninstall();
}

//////////////////////////////////////////////////////////////////////////
// Config / boot
//////////////////////////////////////////////////////////////////////////

bool LibretroHost::InitializeConfig(const char* content)
{
	// Map PCSX2's folder layout into <retro_system_directory>/pcsx2/.
	// BIOS goes to <system>/pcsx2/bios, resources to <system>/pcsx2/resources.
	const char* system_dir = nullptr;
	if (s_environ_cb && s_environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) && system_dir)
		s_system_dir = Path::Combine(system_dir, "pcsx2");
	else
		s_system_dir = "pcsx2";

	EmuFolders::AppRoot = s_system_dir;
	EmuFolders::DataRoot = s_system_dir;
	EmuFolders::Resources = Path::Combine(s_system_dir, "resources");
	EmuFolders::UserResources = EmuFolders::Resources;
	EmuFolders::Settings = Path::Combine(s_system_dir, "inis");

	// crash dumps belong in our data directory, not the frontend's cwd
	CrashHandler::SetWriteDirectory(EmuFolders::DataRoot);

	if (!FileSystem::DirectoryExists(EmuFolders::Resources.c_str()))
	{
		// Not fatal any more: the shaders and fonts the core cannot start without
		// are built into it. What is left in that directory - the game database,
		// the patches - only costs the feature that wants it.
		Console.WarningFmt("No resources directory at '{}'. The core will run, but the game database and "
						   "patches will be unavailable; copy the 'resources' directory from a matching "
						   "PCSX2 build there to get them.",
			EmuFolders::Resources);
	}

	const char* error;
	if (!VMManager::PerformEarlyHardwareChecks(&error))
	{
		Console.ErrorFmt("Hardware check failed: {}", error);
		return false;
	}

	{
		// ImGui keeps the span, so whatever backs it has to outlive this scope:
		// the mapping stays for the process, and the embedded copy is static data.
		std::span<const u8> roboto_data;

#ifdef PCSX2_EMBEDDED_RESOURCES
		if (EmbeddedResourcesPreferred())
		{
			if (const std::optional<std::string_view> embedded = GetEmbeddedResource("fonts/Roboto-Regular.ttf"))
				roboto_data = std::span<const u8>(reinterpret_cast<const u8*>(embedded->data()), embedded->size());
		}
#endif

		if (roboto_data.empty())
		{
			const std::string roboto_path =
				EmuFolders::GetOverridableResourcePath("fonts" FS_OSPATH_SEPARATOR_STR "Roboto-Regular.ttf");
			roboto_data = FileSystem::MapBinaryFileForRead(roboto_path.c_str());
			if (roboto_data.empty())
			{
				Console.ErrorFmt("Failed to load font file '{}'.", roboto_path);
				return false;
			}
		}

		std::vector<ImGuiManager::FontInfo> fonts;
		ImGuiManager::FontInfo fi{};
		fi.data = roboto_data;
		fi.exclude_ranges = {};
		fi.face_name = nullptr;
		fi.is_emoji_font = false;
		fonts.push_back(fi);

		ImGuiManager::SetFonts(std::move(fonts));
	}

	MemorySettingsInterface& si = s_settings_interface;

	// content can be loaded repeatedly in one core session (RetroArch's
	// "Close Content" keeps the core resident); the base layer may only be
	// registered once
	static bool s_settings_layer_registered = false;
	if (!s_settings_layer_registered)
	{
		Host::Internal::SetBaseSettingsLayer(&si);
		s_settings_layer_registered = true;
	}

	VMManager::SetDefaultSettings(si, true, true, true, true, true);

	// memory cards in the folder Memory Card Folder chooses (#76)
	CopyMemoryCards();
	{
		const std::string memcards = MemcardsDirectory();
		if (!memcards.empty())
		{
			// with no card anywhere yet, the folder is made here: PCSX2
			// creates the new cards in it but not the folder itself, which
			// in <saves> does not exist on a fresh setup (#76)
			if (!FileSystem::EnsureDirectoryExists(memcards.c_str(), true))
				Console.WarningFmt("Cannot create the memory card folder '{}'.", memcards);
			si.SetStringValue("Folders", "MemoryCards", memcards.c_str());
		}
	}

	// If the user dropped a standalone PCSX2.ini into <system>/pcsx2/inis,
	// adopt its emulation settings as the baseline. Core options and the
	// libretro-specific overrides still apply on top, and host-side sections
	// (folders, UI, input bindings, audio device, logging, ...) are ignored.
	{
		const std::string ini_path = Path::Combine(EmuFolders::Settings, "PCSX2.ini");
		INISettingsInterface ini(ini_path);
		if (FileSystem::FileExists(ini_path.c_str()) && ini.Load())
		{
			static constexpr const char* merge_sections[] = {
				"EmuCore",
				"EmuCore/Speedhacks",
				"EmuCore/CPU",
				"EmuCore/CPU/Recompiler",
				"EmuCore/GS",
				"EmuCore/Gamefixes",
				"MemoryCards",
				"DEV9/Eth",
				"DEV9/Hdd",
			};

			u32 merged = 0;
			for (const char* section : merge_sections)
			{
				for (const auto& [key, value] : ini.GetKeyValueList(section))
				{
					s_settings_interface.SetStringValue(section, key.c_str(), value.c_str());
					merged++;
				}
			}
			Console.WriteLnFmt("Adopted {} settings from standalone config '{}'.", merged, ini_path);
		}
	}

	// The folder next to the game can be read-only. Only replacement
	// lookups use it, so dumping a texture still writes to system/pcsx2.
	std::string replacements;
	retro_variable pack = {"pcsx2_texture_replacements", nullptr};
	if (s_environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pack) && pack.value)
	{
		const bool adjacent = std::strcmp(pack.value, "content") == 0;
		if (content && adjacent)
			replacements = Path::Combine(Path::GetDirectory(content), "textures");
		if (adjacent || std::strcmp(pack.value, "system") == 0)
			si.SetBoolValue("EmuCore/GS", "LoadTextureReplacements", true);
		else if (std::strcmp(pack.value, "disabled") == 0)
			si.SetBoolValue("EmuCore/GS", "LoadTextureReplacements", false);
	}
	GSTextureReplacements::SetReplacementDirectory(std::move(replacements));

	VMManager::Internal::LoadStartupSettings();

	EmuFolders::EnsureFoldersExist();
	return true;
}

void LibretroHost::SettingsOverride()
{
	// Host vsync is never ours to wait on - the frontend owns the window. The
	// frame limiter is a choice: normally the frontend paces us by blocking on
	// the audio we hand it, and a second limiter underneath that would only
	// fight it. Where that blocking does not happen - an audio driver that
	// underruns instead of waiting, which is what an Android device with no
	// headroom does - nothing paces the VM at all and its own speed variation
	// reaches the screen as jitter. The option puts PCSX2's limiter back for
	// that case.
	s_settings_interface.SetBoolValue("EmuCore/GS", "FrameLimitEnable", s_internal_limiter.load(std::memory_order_acquire));
	s_settings_interface.SetIntValue("EmuCore/GS", "VsyncEnable", false);

	// Renderer comes from the core options (Vulkan or SW-on-Vulkan); Vulkan is
	// the only Linux backend that supports a Surfaceless (swapchain-less)
	// device, and we read frames back anyway.

	// All input comes through the libretro API, not host devices. The default
	// keyboard bindings are left in place — we never feed host key events, so
	// they are inert, and their presence suppresses the "controller not
	// configured" OSD warning.
	s_settings_interface.SetBoolValue("InputSources", "SDL", false);
	s_settings_interface.SetBoolValue("InputSources", "XInput", false);
	s_settings_interface.ClearSection("Hotkeys");

	// v1: no audio output yet
	s_settings_interface.SetStringValue("SPU2/Output", "OutputModule", "nullout");

	// no system console: it would open a real console window on Windows; logs
	// flow through the libretro log interface instead (see HostLogCallback)
	s_settings_interface.SetBoolValue("Logging", "EnableSystemConsole", false);

	// savestates go through retro_serialize as uncompressed zips; speed over
	// size, the frontend can compress its state files itself
	s_settings_interface.SetIntValue("EmuCore", "SavestateCompressionType",
		static_cast<int>(SavestateCompressionMethod::Uncompressed));

	// A Namco System 246/256 game runs on the arcade board's own BIOS (zone COH-H),
	// whatever the option says; a retail game never gets that one picked for it
	if (s_arcade_content)
	{
		FileSystem::FindResultsArray files;
		FileSystem::FindFiles(EmuFolders::Bios.c_str(), "*", FILESYSTEM_FIND_FILES, &files);
		for (const FILESYSTEM_FIND_DATA& fd : files)
		{
			u32 version, region;
			std::string description, zone;
			if (IsBIOS(fd.FileName.c_str(), version, description, region, zone) && zone == "COH-H")
			{
				const std::string filename(Path::GetFileName(fd.FileName));
				Console.WriteLnFmt("Arcade BIOS: {} ({})", filename, description);
				s_settings_interface.SetStringValue("Filenames", "BIOS", filename.c_str());
				break;
			}
		}
	}

	else
	{
		// the arcade BIOS an earlier arcade game left set is no BIOS for this one
		const std::string current = s_settings_interface.GetStringValue("Filenames", "BIOS");
		u32 version, region;
		std::string description, zone;
		if (!current.empty() && IsBIOS(Path::Combine(EmuFolders::Bios, current).c_str(), version, description, region, zone) &&
			zone == "COH-H")
			s_settings_interface.SetStringValue("Filenames", "BIOS", "");
	}

	// pick the first valid BIOS image from <system>/pcsx2/bios if none is configured
	if (s_settings_interface.GetStringValue("Filenames", "BIOS").empty())
	{
		FileSystem::FindResultsArray files;
		FileSystem::FindFiles(EmuFolders::Bios.c_str(), "*", FILESYSTEM_FIND_FILES, &files);
		for (const FILESYSTEM_FIND_DATA& fd : files)
		{
			u32 version, region;
			std::string description, zone;
			if (IsBIOS(fd.FileName.c_str(), version, description, region, zone) && zone != "COH-H")
			{
				const std::string filename(Path::GetFileName(fd.FileName));
				Console.WriteLnFmt("Auto-selected BIOS: {} ({})", filename, description);
				s_settings_interface.SetStringValue("Filenames", "BIOS", filename.c_str());
				break;
			}
		}
	}
}

void LibretroHost::RegisterCoreOptions()
{
	// scan for BIOS images so the option can list them
	s_bios_names.clear();
	s_bios_names.push_back("auto");
	{
		const char* system_dir = nullptr;
		if (s_environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) && system_dir)
		{
			FileSystem::FindResultsArray files;
			FileSystem::FindFiles(Path::Combine(Path::Combine(system_dir, "pcsx2"), "bios").c_str(), "*",
				FILESYSTEM_FIND_FILES, &files);
			for (const FILESYSTEM_FIND_DATA& fd : files)
			{
				u32 version, region;
				std::string description, zone;
				if (IsBIOS(fd.FileName.c_str(), version, description, region, zone))
					s_bios_names.push_back(std::string(Path::GetFileName(fd.FileName)));
			}
		}
	}

	// Scan the .ps2 cards: files, and folder cards as the standalone PCSX2
	// makes them (a directory named *.ps2 holding _pcsx2_superblock; PCSX2
	// opens a directory as a folder card by itself, MemoryCardFile.cpp, #70).
	// This happens before InitializeConfig(), so the existing
	// FileMcd_GetAvailableCards() helper cannot be used here: it reads
	// EmuFolders::MemoryCards, which is populated during startup configuration.
	s_memcard_names.clear();
	{
		const std::string memcards_dir = MemcardsDirectory();
		if (!memcards_dir.empty())
		{
			FileSystem::FindResultsArray files;
			FileSystem::FindFiles(memcards_dir.c_str(), "*", FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_FOLDERS, &files);
			for (const FILESYSTEM_FIND_DATA& fd : files)
			{
				const std::string filename(Path::GetFileName(fd.FileName));
				if (!filename.ends_with(".ps2"))
					continue;
				if ((fd.Attributes & FILESYSTEM_FILE_ATTRIBUTE_DIRECTORY) &&
					!FileSystem::FileExists(Path::Combine(fd.FileName, "_pcsx2_superblock").c_str()))
					continue;
				s_memcard_names.push_back(filename);
			}
		}
	}
	std::sort(s_memcard_names.begin(), s_memcard_names.end());
	s_memcard_names.erase(std::unique(s_memcard_names.begin(), s_memcard_names.end()), s_memcard_names.end());

	// The English definitions live in libretro_core_options.h, where Crowdin's
	// scripts can find them; the lists found on disk are filled into that array
	// below. It outlives this call, so start every call from its pristine state:
	// a key cleared or a default redirected last time must not stick.
	static const std::vector<retro_core_option_v2_definition> pristine(
		std::begin(option_defs_us), std::end(option_defs_us));
	std::copy(pristine.begin(), pristine.end(), option_defs_us);
	auto& definitions = option_defs_us;

	// Do not invent Mcd001.ps2/Mcd002.ps2 entries when the directory is empty.
	// The final two definitions are deliberately last so a null key here only
	// omits the Card selectors while retaining the Enabled options above them.
	if (s_memcard_names.empty())
	{
		for (retro_core_option_v2_definition& def : definitions)
		{
			if (def.key && std::strcmp(def.key, "pcsx2_memcard_slot1_file") == 0)
			{
				def.key = nullptr;
				break;
			}
		}
	}

	// fill in the discovered BIOS list (bounded by the option value array size)
	for (retro_core_option_v2_definition& def : definitions)
	{
		if (!def.key || std::strcmp(def.key, "pcsx2_bios") != 0)
			continue;
		const size_t max_bios = std::min(s_bios_names.size(), std::size(def.values) - 1);
		for (size_t i = 0; i < max_bios; i++)
			def.values[i] = {s_bios_names[i].c_str(), nullptr};
		def.values[max_bios] = {nullptr, nullptr};
		break;
	}

	// fill in the discovered memory card list (bounded by the option value array size)
	bool warned_about_memcard_limit = false;
	for (retro_core_option_v2_definition& def : definitions)
	{
		if (!def.key)
			break;
		if (std::strcmp(def.key, "pcsx2_memcard_slot1_file") != 0 &&
			std::strcmp(def.key, "pcsx2_memcard_slot2_file") != 0)
			continue;

		const size_t max_cards = std::min(s_memcard_names.size(), std::size(def.values) - 1);
		for (size_t i = 0; i < max_cards; i++)
			def.values[i] = {s_memcard_names[i].c_str(), nullptr};
		def.values[max_cards] = {nullptr, nullptr};

		// The declared default (Mcd001.ps2) only exists if the user happens to
		// have that card; naming a value that is not in the list leaves the
		// frontend to pick for us. Fall back to the first card we found.
		bool default_present = false;
		for (size_t i = 0; i < max_cards && !default_present; i++)
			default_present = (std::strcmp(def.default_value, def.values[i].value) == 0);
		if (!default_present && max_cards > 0)
			def.default_value = def.values[0].value;
		if (!warned_about_memcard_limit && s_memcard_names.size() > max_cards)
		{
			Console.WarningFmt("{} memory cards found, but only {} can be exposed as a core option.",
				s_memcard_names.size(), max_cards);
			warned_about_memcard_limit = true;
		}
	}

	// Picks the frontend's language (v2 intl), and falls back to v1 or to
	// legacy "Description; value1|value2" strings for older frontends.
	bool categories_supported = false;
	libretro_set_core_options(s_environ_cb, &categories_supported);
	s_core_options_set = true;
}

// A crosshair drawn into <system>/pcsx2/crosshair.png: a white cross with a
// gap in the middle and a dark edge, so it shows on any background and takes
// the colour the option names. Empty when the file cannot be written.
static std::string LibretroCrosshairImage()
{
	static constexpr u32 SIZE = 33;
	static constexpr u32 WHITE = 0xFFFFFFFFu;
	static constexpr u32 EDGE = 0xFF000000u;

	const std::string path = Path::Combine(LibretroHost::s_system_dir, "crosshair.png");
	if (FileSystem::FileExists(path.c_str()))
		return path;

	std::vector<u32> pixels(SIZE * SIZE, 0);
	const auto arm = [](u32 along, u32 across) {
		// On an arm: within one pixel of the centre line, away from the middle
		const u32 centre = SIZE / 2;
		const u32 off = (across > centre) ? (across - centre) : (centre - across);
		const u32 from_middle = (along > centre) ? (along - centre) : (centre - along);
		if (from_middle < 4 || off > 2)
			return 0u;
		return (off <= 1 && from_middle >= 5 && along != 0 && along != SIZE - 1) ? WHITE : EDGE;
	};
	for (u32 y = 0; y < SIZE; y++)
	{
		for (u32 x = 0; x < SIZE; x++)
		{
			const u32 horizontal = arm(x, y);
			const u32 vertical = arm(y, x);
			pixels[y * SIZE + x] = (horizontal == WHITE || vertical == WHITE) ? WHITE : (horizontal | vertical);
		}
	}

	const RGBA8Image image(SIZE, SIZE, std::move(pixels));
	if (!image.SaveToFile(path.c_str()))
	{
		Console.Error("Could not write the lightgun crosshair to %s", path.c_str());
		return {};
	}
	return path;
}

// The DualShock 2's names for the RetroPad's buttons and sticks, for every
// controller port the pads are read from (UpdateInput). RetroArch labels its
// Quick Menu > Controls with them, where a button can be remapped or unbound
// per game; without them, with Hide Unbound Core Input Descriptors on, that
// list was empty and nothing could be changed there (cubatilles, #50).
static void SetInputDescriptors()
{
	static constexpr std::pair<unsigned, const char*> buttons[] = {
		{RETRO_DEVICE_ID_JOYPAD_UP, "D-Pad Up"},
		{RETRO_DEVICE_ID_JOYPAD_DOWN, "D-Pad Down"},
		{RETRO_DEVICE_ID_JOYPAD_LEFT, "D-Pad Left"},
		{RETRO_DEVICE_ID_JOYPAD_RIGHT, "D-Pad Right"},
		{RETRO_DEVICE_ID_JOYPAD_X, "Triangle"},
		{RETRO_DEVICE_ID_JOYPAD_A, "Circle"},
		{RETRO_DEVICE_ID_JOYPAD_B, "Cross"},
		{RETRO_DEVICE_ID_JOYPAD_Y, "Square"},
		{RETRO_DEVICE_ID_JOYPAD_SELECT, "Select"},
		{RETRO_DEVICE_ID_JOYPAD_START, "Start"},
		{RETRO_DEVICE_ID_JOYPAD_L, "L1"},
		{RETRO_DEVICE_ID_JOYPAD_L2, "L2"},
		{RETRO_DEVICE_ID_JOYPAD_L3, "L3"},
		{RETRO_DEVICE_ID_JOYPAD_R, "R1"},
		{RETRO_DEVICE_ID_JOYPAD_R2, "R2"},
		{RETRO_DEVICE_ID_JOYPAD_R3, "R3"},
	};
	static constexpr struct
	{
		unsigned index, id;
		const char* name;
	} sticks[] = {
		{RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Left Stick X"},
		{RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Left Stick Y"},
		{RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, "Right Stick X"},
		{RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "Right Stick Y"},
	};

	static std::vector<retro_input_descriptor> descriptors;
	descriptors.clear();
	for (unsigned port = 0; port < static_cast<unsigned>(s_pad_map.size()); port++)
	{
		for (const auto& [id, name] : buttons)
			descriptors.push_back({port, RETRO_DEVICE_JOYPAD, 0, id, name});
		for (const auto& stick : sticks)
			descriptors.push_back({port, RETRO_DEVICE_ANALOG, stick.index, stick.id, stick.name});
	}
	descriptors.push_back({0, 0, 0, 0, nullptr});
	if (s_environ_cb)
		s_environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, descriptors.data());
}

// Debug > GS Dump Trigger File: retro_run looks for gsdump.trigger
static bool s_gsdump_trigger = false;

void LibretroHost::ReadCoreOptions(bool startup)
{
	const auto get_option = [](const char* key, const char* fallback) -> const char* {
		retro_variable var = {key, nullptr};
		if (s_environ_cb && s_environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
			return var.value;
		return fallback;
	};

	// Latch the preset for this content. Do not change the manual hardware-fix
	// switch or any INI values: automatic GameDB fixes must stay active.
	if (startup)
	{
		s_settings_interface.SetBoolValue("Libretro", "CPUSpriteRender",
			std::strcmp(get_option("pcsx2_cpu_sprite_render", "disabled"), "enabled") == 0);
	}

	s_gsdump_trigger = std::strcmp(get_option("pcsx2_gsdump_trigger", "disabled"), "enabled") == 0;
	s_opt_lightgun_crosshair = get_option("pcsx2_lightgun_crosshair", "disabled");

	// The default has to name a renderer this build actually has: a core without
	// Vulkan still reads a stale pcsx2_renderer = "vulkan" out of the frontend's
	// config, and on the readback path there is no HW type to clamp it back to.
#if defined(ENABLE_VULKAN)
	const char* renderer = get_option("pcsx2_renderer", "vulkan");
	GSRendererType renderer_type = GSRendererType::VK;
#elif defined(ENABLE_OPENGL)
	const char* renderer = get_option("pcsx2_renderer", "opengl");
	GSRendererType renderer_type = GSRendererType::OGL;
#else
	const char* renderer = get_option("pcsx2_renderer", "software");
	GSRendererType renderer_type = GSRendererType::SW;
#endif
	if (std::strcmp(renderer, "software") == 0)
		renderer_type = GSRendererType::SW;
#ifdef ENABLE_OPENGL
	else if (std::strcmp(renderer, "opengl") == 0)
		renderer_type = GSRendererType::OGL;
#endif
#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
	else if (std::strcmp(renderer, "metal") == 0 || std::strcmp(renderer, "metal-gl") == 0)
		renderer_type = GSRendererType::Metal;
#endif

#ifdef HAVE_PARALLEL_GS
	else if (std::strcmp(renderer, "parallel-gs") == 0)
		renderer_type = GSRendererType::ParallelGS;
	// paraLLEl-GS's device is the frontend's whole Vulkan context, made at load
	// through its own negotiation interface: the session stays on it, and a
	// session that was not started on it cannot switch to it. Neither can a
	// paraLLEl-GS session switch to Software, which presents through the GS
	// device paraLLEl-GS does not have.
	if (s_parallel_gs)
		renderer_type = GSRendererType::ParallelGS;
	else if (renderer_type == GSRendererType::ParallelGS)
		renderer_type = (s_hw_render == HWRender::OpenGL) ? GSRendererType::OGL : GSRendererType::VK;
#endif

#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
	// The session's device is Metal only if the content was started on it;
	// switching to or from Metal, like any hardware API, waits for a restart.
	// Anything else picked mid-session is pulled onto the session's API by
	// the clamp below or by GS.cpp's LibretroClampRenderer.
	if (s_metal_device && renderer_type != GSRendererType::SW)
		renderer_type = GSRendererType::Metal;
#endif

	// The frontend's HW-render context type is negotiated once, when the
	// content loads, and cannot change under a running session — so on a
	// HW-render path the graphics API is fixed for the session even though the
	// option can still be changed. Switching to and from the software renderer
	// stays live: it presents through whichever device is already up.
	if (HWRenderActive() && renderer_type != GSRendererType::SW && renderer_type != GSRendererType::ParallelGS)
	{
		const GSRendererType hw_type =
			(s_hw_render == HWRender::Vulkan) ? GSRendererType::VK : GSRendererType::OGL;
		if (renderer_type != hw_type)
		{
			static bool warned = false;
			if (!warned)
			{
				warned = true;
				Console.WarningFmt("Renderer API can only be changed by restarting the content; "
								   "staying on {}.",
					(hw_type == GSRendererType::VK) ? "Vulkan" : "OpenGL");
			}
			renderer_type = hw_type;
		}
	}

	s_settings_interface.SetIntValue("EmuCore/GS", "Renderer", static_cast<int>(renderer_type));

#ifdef HAVE_PARALLEL_GS
	// paraLLEl-GS. Super sampling: 0 native, 1 2x, 2 4x sparse, 3 4x ordered,
	// 4 8x, 5 16x, 6 16x ordered, 7 32x ordered (4x8). High-res scanout: 0 off,
	// 1 2x, 2 4x, 3 4x tent-filtered, 4 4x at the full field height, 5 both.
	s_settings_interface.SetIntValue("EmuCore/GS", "pgsSuperSampling",
		std::clamp(StringUtil::FromChars<int>(get_option("pcsx2_pgs_super_sampling", "0")).value_or(0), 0, 7));
	s_settings_interface.SetIntValue("EmuCore/GS", "pgsHighResScanout",
		std::clamp(StringUtil::FromChars<int>(get_option("pcsx2_pgs_high_res_scanout", "0")).value_or(0), 0, 5));
	s_settings_interface.SetIntValue("EmuCore/GS", "pgsSuperSampleTextures",
		std::strcmp(get_option("pcsx2_pgs_super_sample_textures", "disabled"), "enabled") == 0);
	s_settings_interface.SetIntValue("EmuCore/GS", "pgsSharpBackbuffer",
		std::strcmp(get_option("pcsx2_pgs_sharp_backbuffer", "disabled"), "enabled") == 0);
	s_settings_interface.SetIntValue("EmuCore/GS", "pgsDisableMipmaps",
		std::strcmp(get_option("pcsx2_pgs_disable_mipmaps", "disabled"), "enabled") == 0);
#endif

	const u32 upscale = std::clamp<u32>(StringUtil::FromChars<u32>(get_option("pcsx2_upscale_multiplier", "1")).value_or(1), 1, GSLibretro::kMaxUpscale);
	s_settings_interface.SetFloatValue("EmuCore/GS", "upscale_multiplier", static_cast<float>(upscale));
	s_opt_upscale = upscale;
	s_out_width.store(DEFAULT_WIDTH * upscale, std::memory_order_release);
	s_out_height.store(DEFAULT_HEIGHT * upscale, std::memory_order_release);
	// The HW-render paths hand the frontend the rendered image directly; only
	// wire the GPU->CPU readback when we're actually on the readback path.
	if (!HWRenderActive())
		GSSetFramebufferReadback(&FramebufferReadbackCallback, MAX_WIDTH, MAX_HEIGHT);

	// graphics quality
	const auto get_int_option = [&get_option](const char* key, const char* fallback) {
		return StringUtil::FromChars<int>(get_option(key, fallback)).value_or(StringUtil::FromChars<int>(fallback).value_or(0));
	};

	static constexpr std::pair<const char*, AccBlendLevel> blend_levels[] = {
		{"minimum", AccBlendLevel::Minimum}, {"basic", AccBlendLevel::Basic}, {"medium", AccBlendLevel::Medium},
		{"high", AccBlendLevel::High}, {"full", AccBlendLevel::Full}, {"maximum", AccBlendLevel::Maximum}};
	// GSHardwareDownloadMode: Enabled=0, Unsynchronized=3, Disabled=4
	{
		const char* dl = get_option("pcsx2_hw_download_mode", "accurate");
		int dl_mode = 0;
		if (std::strcmp(dl, "unsynchronized") == 0)
			dl_mode = 3;
		else if (std::strcmp(dl, "disabled") == 0)
			dl_mode = 4;
		s_settings_interface.SetIntValue("EmuCore/GS", "HWDownloadMode", dl_mode);
	}

	const char* blend = get_option("pcsx2_blending_accuracy", "basic");
	for (const auto& [name, level] : blend_levels)
	{
		if (std::strcmp(blend, name) == 0)
		{
			s_settings_interface.SetIntValue("EmuCore/GS", "accurate_blending_unit", static_cast<int>(level));
			break;
		}
	}

	s_settings_interface.SetBoolValue("EmuCore/GS", "HWROV",
		std::strcmp(get_option("pcsx2_rov", "disabled"), "enabled") == 0);

	static constexpr std::pair<const char*, BiFiltering> bi_filters[] = {
		{"nearest", BiFiltering::Nearest}, {"bilinear_ps2", BiFiltering::PS2},
		{"bilinear_forced", BiFiltering::Forced}, {"bilinear_forced_sprite", BiFiltering::Forced_But_Sprite}};
	const char* bi = get_option("pcsx2_texture_filtering", "bilinear_ps2");
	for (const auto& [name, mode] : bi_filters)
	{
		if (std::strcmp(bi, name) == 0)
		{
			s_settings_interface.SetIntValue("EmuCore/GS", "filter", static_cast<int>(mode));
			break;
		}
	}

	static constexpr std::pair<const char*, TriFiltering> tri_filters[] = {
		{"auto", TriFiltering::Automatic}, {"off", TriFiltering::Off}, {"ps2", TriFiltering::PS2},
		{"forced", TriFiltering::Forced}};
	const char* tri = get_option("pcsx2_trilinear_filtering", "auto");
	for (const auto& [name, mode] : tri_filters)
	{
		if (std::strcmp(tri, name) == 0)
		{
			s_settings_interface.SetIntValue("EmuCore/GS", "TriFilter", static_cast<int>(mode));
			break;
		}
	}

	s_settings_interface.SetIntValue("EmuCore/GS", "MaxAnisotropy", get_int_option("pcsx2_anisotropic_filtering", "0"));
	s_settings_interface.SetIntValue("EmuCore/GS", "dithering_ps2", get_int_option("pcsx2_dithering", "2"));
	s_settings_interface.SetBoolValue("EmuCore/GS", "hw_mipmap",
		std::strcmp(get_option("pcsx2_mipmapping", "enabled"), "enabled") == 0);
	s_settings_interface.SetIntValue("EmuCore/GS", "deinterlace_mode", get_int_option("pcsx2_deinterlace_mode", "0"));
	s_settings_interface.SetBoolValue("EmuCore/GS", "fxaa",
		std::strcmp(get_option("pcsx2_fxaa", "disabled"), "enabled") == 0);
	s_settings_interface.SetIntValue("EmuCore/GS", "CASMode",
		std::strcmp(get_option("pcsx2_cas_mode", "disabled"), "sharpen") == 0 ?
			static_cast<int>(GSCASMode::SharpenOnly) :
			static_cast<int>(GSCASMode::Disabled));
	s_settings_interface.SetIntValue("EmuCore/GS", "CASSharpness", get_int_option("pcsx2_cas_sharpness", "50"));
	s_settings_interface.SetBoolValue("EmuCore/GS", "SkipDuplicateFrames",
		std::strcmp(get_option("pcsx2_skip_duplicate_frames", "enabled"), "enabled") == 0);
	s_internal_limiter.store(std::strcmp(get_option("pcsx2_frame_limiter", "frontend"), "internal") == 0,
		std::memory_order_release);
	s_previous_frame.store(std::strcmp(get_option("pcsx2_frame_handover", "in_step"), "previous") == 0,
		std::memory_order_release);

	// How much audio the emulator keeps buffered before the frontend takes it.
	// PCSX2's own default is 50ms, chosen for a native backend it hands samples
	// to directly; a core sits behind a frontend that adds its own latency and
	// pulls once per retro_run, so the same 50ms empties on any hitch. Changing
	// it recreates the output stream (SPU2::CheckForConfigChanges), so it
	// applies without a restart.
	s_settings_interface.SetIntValue("SPU2/Output", "BufferMS", get_int_option("pcsx2_audio_buffer_ms", "100"));

	// patches
	const bool widescreen = std::strcmp(get_option("pcsx2_widescreen_patches", "disabled"), "enabled") == 0;
	s_settings_interface.SetBoolValue("EmuCore", "EnableWideScreenPatches", widescreen);
	s_settings_interface.SetBoolValue("EmuCore", "EnableNoInterlacingPatches",
		std::strcmp(get_option("pcsx2_no_interlacing_patches", "disabled"), "enabled") == 0);
	s_settings_interface.SetBoolValue("EmuCore", "EnableCheats",
		std::strcmp(get_option("pcsx2_cheats", "disabled"), "enabled") == 0);

	// reported display aspect
	const char* aspect = get_option("pcsx2_aspect_ratio", "auto");
	float aspect_value = 4.0f / 3.0f;
	if (std::strcmp(aspect, "16:9") == 0 || (std::strcmp(aspect, "auto") == 0 && widescreen))
		aspect_value = 16.0f / 9.0f;
	s_aspect_bits.store(std::bit_cast<u32>(aspect_value), std::memory_order_release);
	// The GS's own setting, which is what the aspect reported with each frame
	// comes from; without it Auto 4:3/3:2 stayed, and 4:3 or 16:9 chosen here
	// changed nothing once a frame was out
	s_settings_interface.SetStringValue("EmuCore/GS", "AspectRatio",
		std::strcmp(aspect, "4:3") == 0 ? "4:3" : std::strcmp(aspect, "16:9") == 0 ? "16:9" : "Auto 4:3/3:2");

	// On-Screen Notifications: PCSX2's message position None draws none
	// (ImGuiManager drops posted messages); top left as in standalone
	s_settings_interface.SetIntValue("EmuCore/GS", "OsdMessagesPos",
		static_cast<int>(std::strcmp(get_option("pcsx2_osd_messages", "enabled"), "disabled") == 0 ?
			OsdOverlayPos::None : OsdOverlayPos::TopLeft));

	// performance
	// PCEE2_OSD=1: performance overlay (fps/speed + EE/GS/VU thread loads +
	// GPU usage) for diagnosing whether a heavy scene is CPU- or GPU-bound.
	if (std::getenv("PCEE2_OSD"))
	{
		s_settings_interface.SetBoolValue("EmuCore/GS", "OsdShowSpeed", true);
		s_settings_interface.SetBoolValue("EmuCore/GS", "OsdShowFPS", true);
		s_settings_interface.SetBoolValue("EmuCore/GS", "OsdShowResolution", true);
		s_settings_interface.SetBoolValue("EmuCore/GS", "OsdShowCPU", true);
		s_settings_interface.SetBoolValue("EmuCore/GS", "OsdShowGPU", true);
	}

	// MTVU: VU1 on its own thread — the single biggest speedup on multi-core
	// ARM (pcee2's base defaults it off; yaps2's libretro core defaults it on).
	s_settings_interface.SetBoolValue("EmuCore/Speedhacks", "vuThread",
		std::strcmp(get_option("pcsx2_mtvu", "enabled"), "enabled") == 0);
	s_settings_interface.SetBoolValue("EmuCore/Speedhacks", "vu1Instant",
		std::strcmp(get_option("pcsx2_instant_vu1", "enabled"), "enabled") == 0);
	s_settings_interface.SetIntValue("EmuCore/Speedhacks", "EECycleRate", get_int_option("pcsx2_ee_cycle_rate", "0"));
	s_settings_interface.SetIntValue("EmuCore/Speedhacks", "EECycleSkip", get_int_option("pcsx2_ee_cycle_skip", "0"));

	// multitap: enable adapters and build the libretro-port -> pad-index map
	{
		const char* multitap = get_option("pcsx2_multitap", "disabled");
		const bool mt1 = (std::strcmp(multitap, "port1") == 0 || std::strcmp(multitap, "both") == 0);
		const bool mt2 = (std::strcmp(multitap, "port2") == 0 || std::strcmp(multitap, "both") == 0);
		s_settings_interface.SetBoolValue("Pad", "MultitapPort1", mt1);
		s_settings_interface.SetBoolValue("Pad", "MultitapPort2", mt2);

		s_pad_map.clear();
		s_pad_map.push_back(0); // 1A
		if (mt1)
		{
			s_pad_map.push_back(2); // 1B
			s_pad_map.push_back(3); // 1C
			s_pad_map.push_back(4); // 1D
		}
		s_pad_map.push_back(1); // 2A
		if (mt2)
		{
			s_pad_map.push_back(5); // 2B
			s_pad_map.push_back(6); // 2C
			s_pad_map.push_back(7); // 2D
		}

		SetInputDescriptors();

		// all mapped pads are DualShock 2s, with the configured analog response
		const float axis_scale = static_cast<float>(get_int_option("pcsx2_axis_scale", "133")) / 100.0f;
		const float axis_deadzone = static_cast<float>(get_int_option("pcsx2_axis_deadzone", "0")) / 100.0f;
		for (const u32 pad : s_pad_map)
		{
			const std::string section = fmt::format("Pad{}", pad + 1);
			s_settings_interface.SetStringValue(section.c_str(), "Type", "DualShock2");
			s_settings_interface.SetFloatValue(section.c_str(), "AxisScale", axis_scale);
			s_settings_interface.SetFloatValue(section.c_str(), "Deadzone", axis_deadzone);
		}

		s_rumble_enabled = std::strcmp(get_option("pcsx2_rumble", "enabled"), "enabled") == 0;

		const char* combo = get_option("pcsx2_analog_combo", "l3_r3");
		s_analog_combo = std::strcmp(combo, "disabled") == 0 ? 0 :
			std::strcmp(combo, "l1_r1_select") == 0       ? 2 :
			std::strcmp(combo, "l1_r1_start") == 0        ? 3 :
															1;
	}

	// lightguns: configure GunCon2 USB devices; the presence of the Relative*
	// binding keys switches the device to relative-axis aiming, which we feed
	// from the frontend's lightgun coordinates
	if (startup)
	{
		const char* lightgun = get_option("pcsx2_lightgun", "disabled");
		s_lightgun_mask = 0;
		if (std::strcmp(lightgun, "usb1") == 0 || std::strcmp(lightgun, "both") == 0)
			s_lightgun_mask |= 1;
		if (std::strcmp(lightgun, "usb2") == 0 || std::strcmp(lightgun, "both") == 0)
			s_lightgun_mask |= 2;

		const char* mouse = get_option("pcsx2_usb_mouse", "disabled");
		s_mouse_mask = 0;
		if (std::strcmp(mouse, "usb1") == 0)
			s_mouse_mask = 1;
		else if (std::strcmp(mouse, "usb2") == 0)
			s_mouse_mask = 2;
		s_mouse_mask &= ~s_lightgun_mask;
		s_mouse_buttons = {};

		for (u32 usb_port = 0; usb_port < 2; usb_port++)
		{
			const std::string section = fmt::format("USB{}", usb_port + 1);
			if (s_lightgun_mask & (1u << usb_port))
			{
				s_settings_interface.SetStringValue(section.c_str(), "Type", "guncon2");
				for (const char* bind : {"RelativeLeft", "RelativeRight", "RelativeUp", "RelativeDown"})
					s_settings_interface.SetStringValue(section.c_str(), fmt::format("guncon2_{}", bind).c_str(), "None");

				// The crosshair: PCSX2's own software cursor, which it draws
				// over the picture where the gun aims, from an image the user
				// picks in its settings. The core brings the image itself
				// (written into the system folder) and sizes it with the
				// internal resolution, which is the size of the frame it is
				// drawn into.
				const char* crosshair = get_option("pcsx2_lightgun_crosshair", "disabled");
				const std::string cursor_path = LibretroCrosshairImage();
				if (std::strcmp(crosshair, "disabled") != 0 && !cursor_path.empty())
				{
					s_settings_interface.SetStringValue(section.c_str(), "guncon2_cursor_path", cursor_path.c_str());
					s_settings_interface.SetFloatValue(section.c_str(), "guncon2_cursor_scale", static_cast<float>(s_opt_upscale));
					s_settings_interface.SetStringValue(section.c_str(), "guncon2_cursor_color", crosshair);
				}
				else
				{
					s_settings_interface.SetStringValue(section.c_str(), "guncon2_cursor_path", "");
				}
			}
			else if (s_mouse_mask & (1u << usb_port))
			{
				s_settings_interface.SetStringValue(section.c_str(), "Type", "hidmouse");
			}
			else
			{
				s_settings_interface.SetStringValue(section.c_str(), "Type", "None");
			}
		}
	}

	if (startup)
	{
		const char* bios = get_option("pcsx2_bios", "auto");
		if (std::strcmp(bios, "auto") != 0)
			s_settings_interface.SetStringValue("Filenames", "BIOS", bios);

		s_settings_interface.SetBoolValue("EmuCore", "EnableFastBoot",
			std::strcmp(get_option("pcsx2_fast_boot", "enabled"), "enabled") == 0);

		// Diagnostic toggles: the master switch forces every CPU to its
		// interpreter when off; the four per-CPU switches then let a tester
		// re-enable the dynarecs one at a time to bisect which recompiler
		// causes a crash. Effective enable = master AND per-CPU. Recompiler
		// enables are latched when the CPUs are created, so this only takes
		// effect on a fresh boot.
		const bool jit = std::strcmp(get_option("pcsx2_cpu_recompiler", "enabled"), "enabled") == 0;
		const auto rec_on = [&](const char* key) {
			return jit && std::strcmp(get_option(key, "enabled"), "enabled") == 0;
		};
		const bool ee = rec_on("pcsx2_rec_ee");
		const bool iop = rec_on("pcsx2_rec_iop");
		const bool vu0 = rec_on("pcsx2_rec_vu0");
		const bool vu1 = rec_on("pcsx2_rec_vu1");
		s_settings_interface.SetBoolValue("EmuCore/CPU/Recompiler", "EnableEE", ee);
		s_settings_interface.SetBoolValue("EmuCore/CPU/Recompiler", "EnableIOP", iop);
		s_settings_interface.SetBoolValue("EmuCore/CPU/Recompiler", "EnableVU0", vu0);
		s_settings_interface.SetBoolValue("EmuCore/CPU/Recompiler", "EnableVU1", vu1);
		if (!(ee && iop && vu0 && vu1))
			Console.WriteLnFmt("Recompiler state via core options: EE={} IOP={} VU0={} VU1={} (off = interpreter).",
				ee, iop, vu0, vu1);
	}

	// Memory Card options are read at startup and whenever RetroArch reports a
	// Core Option change. Keep all four values in the same settings layer before
	// the caller's single VMManager::ApplySettings() so PCSX2 can perform its
	// native change detection and eject/reopen path.
	s_settings_interface.SetBoolValue("MemoryCards", "Slot1_Enable",
		std::strcmp(get_option("pcsx2_memcard_slot1_enable", "enabled"), "enabled") == 0);
	s_settings_interface.SetBoolValue("MemoryCards", "Slot2_Enable",
		std::strcmp(get_option("pcsx2_memcard_slot2_enable", "enabled"), "enabled") == 0);
	if (startup)
	{
		// The discovered list controls which selectors are registered, not
		// whether RetroArch has a current value for those selectors.
		if (!s_memcard_names.empty())
		{
			s_settings_interface.SetStringValue("MemoryCards", "Slot1_Filename",
				get_option("pcsx2_memcard_slot1_file", "Mcd001.ps2"));
			s_settings_interface.SetStringValue("MemoryCards", "Slot2_Filename",
				get_option("pcsx2_memcard_slot2_file", "Mcd002.ps2"));
		}
	}
	else
	{
		// Runtime reads must not be gated by the registration-time candidate
		// list. Query both keys every time and leave the existing setting alone
		// if the frontend does not expose one of them.
		if (const char* filename = get_option("pcsx2_memcard_slot1_file", nullptr))
			s_settings_interface.SetStringValue("MemoryCards", "Slot1_Filename", filename);
		if (const char* filename = get_option("pcsx2_memcard_slot2_file", nullptr))
			s_settings_interface.SetStringValue("MemoryCards", "Slot2_Filename", filename);
	}
}

// Only the CPU thread can retire work. Once a callback has started it may
// still be writing to the caller's buffer, even if the frontend stops the VM.
static void CancelPendingCPUWork()
{
	std::deque<CPUWork> cancelled;
	{
		std::unique_lock lock(s_cpu_work_mutex);
		s_running.store(false, std::memory_order_release);
		cancelled.swap(s_cpu_work);
		s_cpu_work_pending.store(false, std::memory_order_release);
		for (CPUWork& work : cancelled)
		{
			if (work.done)
				*work.done = true;
		}
	}
	s_cpu_work_completed.notify_all();
}

void LibretroHost::CPUThreadMain()
{
	s_is_cpu_thread = true;
	// The EE/IOP thread is the emulator's critical path; keep it on the performance cores.
	Threading::SetCurrentThreadHighPerformance();

	const bool init_ok = VMManager::Internal::CPUThreadInitialize();
	if (!init_ok)
		Console.Error("CPUThreadInitialize() failed.");
	s_cpu_thread_initialized.store(true, std::memory_order_release);

	for (;;)
	{
		{
			std::unique_lock lock(s_session_mutex);
			s_session_cv.wait(lock, []() { return s_boot_requested || s_exit_requested; });
			if (s_exit_requested)
			{
				lock.unlock();
				CancelPendingCPUWork();
				break;
			}
			s_boot_requested = false;
		}

		// HW render: the GS can only open once the frontend's context exists —
		// on Vulkan its context negotiation opens MTGS itself (GSDeviceVK adopts
		// the shared instance) and then fires context_reset; on GL context_reset
		// is where the frontend's context gets captured to share from. Booting
		// the VM before that would open the GS against a context of our own.
		while (init_ok && HWRenderActive() && !s_context_ready.load(std::memory_order_acquire) &&
			s_running.load(std::memory_order_acquire))
			std::this_thread::sleep_for(std::chrono::milliseconds(1));

		std::string boot_error;
		if (init_ok)
		{
			VMManager::ApplySettings();
			Error error;

			if (VMManager::Initialize(s_boot_params, &error) == VMBootResult::StartupSuccess)
			{
				VMManager::SetState(VMState::Running);
				// Nominal means the VM throttles itself to the console's rate;
				// Unlimited leaves the pacing to the frontend, which is the default.
				VMManager::SetLimiterMode(s_internal_limiter.load(std::memory_order_acquire) ?
					LimiterModeType::Nominal : LimiterModeType::Unlimited);
				while (s_running.load(std::memory_order_acquire))
				{
					const VMState state = VMManager::GetState();
					if (state == VMState::Resetting)
					{
						// retro_reset() (via Host::RunOnCPUThread) already called
						// VMManager::Reset() once to get here - that call only
						// flagged VMState::Resetting and returned, because it ran
						// while state was Running (see VMManager::Reset()'s own
						// comment: it exits the rec's tight execution loop first,
						// then expects to be called again to do the real work).
						// Calling it again now, with state == Resetting, bypasses
						// that early-out and actually runs hwReset()/SPU2::Reset()/
						// etc., ending by flipping state back to Running - exactly
						// the pattern every other PCSX2 frontend's main loop uses
						// (see QtHost's `case VMState::Resetting: VMManager::Reset();`).
						// Without this case here, this loop's condition just saw a
						// non-Running state and fell through to VMManager::Shutdown()
						// below - i.e. "Reštart" silently tore the whole VM down
						// instead of resetting it, out from under retro_run() still
						// being called every frame by the frontend. This is also why
						// the lock has to be here and not in retro_reset(): this is
						// where SPU2's output stream is actually torn down and
						// recreated, not there.
						std::unique_lock lock(s_audio_stream_mutex);
						VMManager::Reset();
						continue;
					}

					if (state != VMState::Running)
						break;

					VMManager::Execute();
				}
				VMManager::Shutdown(false);
			}
			else
			{
				Console.Error("VMManager::Initialize() failed.");
				boot_error = error.GetDescription();
				if (boot_error.empty())
					boot_error = "Failed to start the virtual machine.";
			}
		}
		else
		{
			boot_error = "Failed to initialize the emulation thread.";
		}

		// A failed boot never reaches the first vsync that would service
		// an early save request. No work may cross into the next game.
		CancelPendingCPUWork();

		// wake up a potentially waiting retro_run()
		{
			std::unique_lock lock(s_frame_mutex);
			s_boot_error = std::move(boot_error);
			s_session_ended = true;
		}
		s_frame_cv.notify_all();

		// let retro_unload_game() proceed
		{
			std::unique_lock lock(s_session_mutex);
			s_session_active = false;
		}
		s_session_cv.notify_all();
	}

	if (init_ok)
		VMManager::Internal::CPUThreadShutdown();
}

void LibretroHost::DrainCPUWork()
{
	std::deque<CPUWork> work;
	{
		std::unique_lock lock(s_cpu_work_mutex);
		work.swap(s_cpu_work);
		s_cpu_work_pending.store(false, std::memory_order_release);
	}
	for (CPUWork& item : work)
	{
		item.function();
		if (item.done)
		{
			std::unique_lock lock(s_cpu_work_mutex);
			*item.done = true;
			s_cpu_work_completed.notify_all();
		}
	}
}

//////////////////////////////////////////////////////////////////////////
// Vulkan context negotiation (ported from yaps2). create_device runs on the
// frontend thread while it builds its Vulkan context: it stashes the shared
// instance/GPU + the frontend's required extensions/layers/features into
// VKLibretro::Init, then opens MTGS so GSDeviceVK constructs against the shared
// device (its vkCreateDevice is intercepted by the VKLibretro wraps, which
// capture the resulting VkDevice for the reply below).
//////////////////////////////////////////////////////////////////////////
#ifdef ENABLE_VULKAN
static const VkApplicationInfo* GetVulkanApplicationInfo(void)
{
	static VkApplicationInfo app_info{VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app_info.pApplicationName = "PCEE2";
	app_info.applicationVersion = VK_MAKE_VERSION(2, 0, 0);
	app_info.pEngineName = "PCEE2";
	app_info.engineVersion = VK_MAKE_VERSION(2, 0, 0);
	app_info.apiVersion = VK_API_VERSION_1_1;
	return &app_info;
}

#ifdef __APPLE__
// Negotiation v2 create_instance: lets the core put its own settings on the VkInstance the
// frontend creates (the wrapper still adds the frontend's required/optional extensions and
// layers). On macOS this is the only place the core can configure MoltenVK, which reads its
// configuration once per instance, at creation.
static VkInstance CreateVulkanInstance(PFN_vkGetInstanceProcAddr get_instance_proc_addr, const VkApplicationInfo* app,
	retro_vulkan_create_instance_wrapper_t create_instance_wrapper, void* opaque)
{
	VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	info.pApplicationInfo = app;

	// MoltenVK defaults to synchronous queue submits: vkQueueSubmit encodes the whole
	// frame's Metal command buffers on the calling thread - the GS thread - while holding
	// the queue lock shared with the frontend (profiled: ~15% of GS-thread time in
	// MVKQueueCommandBufferSubmission::execute, plus waits on that lock). Turning it off
	// makes MoltenVK hand the encoding to a serial GCD queue per VkQueue (ordering is
	// preserved), so the GS thread returns to emulation immediately. Set through the
	// standard VK_EXT_layer_settings extension, which MoltenVK only honours when it is
	// enabled.
	//
	// Opt-in (PCSX2_MVK_ASYNC_SUBMIT=1): with async submits MoltenVK's vkAcquireNextImageKHR can release an image's
	// drawable while that image's present is still queued on the async queue, and the
	// queued present then uses a freed drawable - a crash at random during play (the same
	// code in MoltenVK 1.4.2).
	static const VkBool32 kSynchronousSubmits = VK_FALSE;
	static const VkLayerSettingEXT kMoltenVKSettings[] = {
		{"MoltenVK", "MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &kSynchronousSubmits},
	};
	static const char* const kLayerSettingsExtension = VK_EXT_LAYER_SETTINGS_EXTENSION_NAME;
	VkLayerSettingsCreateInfoEXT layer_settings{VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT};

	// Not a core option: it crashes at random (above), so it is kept for testing
	// behind an environment variable until MoltenVK's present is fixed.
	const char* const async_env = std::getenv("PCSX2_MVK_ASYNC_SUBMIT");
	const bool async_submit = async_env && std::strcmp(async_env, "1") == 0;
	if (async_submit)
	{
		// Only ask for the extension when the implementation offers it, so a non-MoltenVK
		// driver (or an older MoltenVK) still gets a plain instance.
		bool has_layer_settings = false;
		const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
			get_instance_proc_addr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
		u32 count = 0;
		if (enumerate && enumerate(nullptr, &count, nullptr) == VK_SUCCESS && count > 0)
		{
			std::vector<VkExtensionProperties> props(count);
			if (enumerate(nullptr, &count, props.data()) == VK_SUCCESS)
			{
				for (u32 i = 0; i < count && !has_layer_settings; i++)
					has_layer_settings = (std::strcmp(props[i].extensionName, kLayerSettingsExtension) == 0);
			}
		}

		if (has_layer_settings)
		{
			layer_settings.settingCount = static_cast<u32>(std::size(kMoltenVKSettings));
			layer_settings.pSettings = kMoltenVKSettings;
			info.pNext = &layer_settings;
			info.enabledExtensionCount = 1;
			info.ppEnabledExtensionNames = &kLayerSettingsExtension;
			Console.WriteLn("Vulkan: requesting asynchronous MoltenVK queue submits.");
		}
		else
		{
			Console.Warning("Vulkan: VK_EXT_layer_settings unavailable; MoltenVK keeps synchronous submits.");
		}
	}

	return create_instance_wrapper(opaque, &info);
}
#endif

static bool OpenGSOnNegotiatedDevice(retro_vulkan_context* context);

static bool CreateVulkanDevice(retro_vulkan_context* context, VkInstance instance, VkPhysicalDevice gpu,
	VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_instance_proc_addr, const char** required_device_extensions,
	unsigned num_required_device_extensions, const char** required_device_layers,
	unsigned num_required_device_layers, const VkPhysicalDeviceFeatures* required_features)
{
	VKLibretro::Init.instance = instance;
	VKLibretro::Init.gpu = gpu;
	VKLibretro::Init.get_instance_proc_addr = get_instance_proc_addr;
	VKLibretro::Init.required_device_extensions = required_device_extensions;
	VKLibretro::Init.num_required_device_extensions = num_required_device_extensions;
	VKLibretro::Init.required_device_layers = required_device_layers;
	VKLibretro::Init.num_required_device_layers = num_required_device_layers;
	VKLibretro::Init.required_features = required_features;
	VKLibretro::Init.create_device_wrapper = nullptr;
	VKLibretro::Init.create_device_opaque = nullptr;
	return OpenGSOnNegotiatedDevice(context);
}

// v2: the frontend creates the device itself, through the wrapper, from the
// create info GSDeviceVK builds. Preferred by a frontend that has it (Craig).
static bool CreateVulkanDevice2(retro_vulkan_context* context, VkInstance instance, VkPhysicalDevice gpu,
	VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
	retro_vulkan_create_device_wrapper_t create_device_wrapper, void* opaque)
{
	VKLibretro::Init.instance = instance;
	VKLibretro::Init.gpu = gpu;
	VKLibretro::Init.get_instance_proc_addr = get_instance_proc_addr;
	VKLibretro::Init.required_device_extensions = nullptr;
	VKLibretro::Init.num_required_device_extensions = 0;
	VKLibretro::Init.required_device_layers = nullptr;
	VKLibretro::Init.num_required_device_layers = 0;
	VKLibretro::Init.required_features = nullptr;
	VKLibretro::Init.create_device_wrapper = create_device_wrapper;
	VKLibretro::Init.create_device_opaque = opaque;
	const bool ok = OpenGSOnNegotiatedDevice(context);
	// The wrapper is only valid inside this call.
	VKLibretro::Init.create_device_wrapper = nullptr;
	VKLibretro::Init.create_device_opaque = nullptr;
	return ok;
}

static bool OpenGSOnNegotiatedDevice(retro_vulkan_context* context)
{
	// Bring up the GS thread now: GSDeviceVK adopts Init.instance/gpu and the
	// wrapped vkCreateDevice fills Init.device with the shared device.
	if (!MTGS::IsOpen() && !MTGS::WaitForOpen())
	{
		Console.Error("MTGS::WaitForOpen failed during Vulkan negotiation.");
		return false;
	}

	GSDeviceVK* dev = GSDeviceVK::GetInstance();
	if (!dev || VKLibretro::Init.device == VK_NULL_HANDLE)
	{
		Console.Error("GS device missing after negotiation open.");
		return false;
	}

	context->gpu = dev->GetPhysicalDevice();
	context->device = VKLibretro::Init.device;
	context->queue = dev->GetGraphicsQueue();
	context->queue_family_index = dev->GetGraphicsQueueFamilyIndex();
	context->presentation_queue = context->queue;
	context->presentation_queue_family_index = context->queue_family_index;
	return true;
}
#endif

static void OnContextReset(void)
{
	retro_hw_render_interface* iface = nullptr;

#ifdef ENABLE_VULKAN
	if (!s_environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface ||
		iface->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN)
	{
		Console.Error("Failed to get Vulkan HW render interface.");
		return;
	}
	VKLibretro::SetHWRenderInterface(iface);
#ifdef HAVE_PARALLEL_GS
	if (s_parallel_gs)
		ParallelGSRenderer::SetHWRenderInterface(reinterpret_cast<retro_hw_render_interface_vulkan*>(iface));
#endif
#endif

	s_context_ready.store(true, std::memory_order_release);
}

static void OnContextDestroy(void)
{
	// Called by the frontend on its own thread whenever it tears the video
	// driver down under us - a fullscreen toggle (RetroArch's F) does it just
	// like an av_info change. The GS thread keeps running and every queue
	// submit goes through the interface that is about to be retired, so stop
	// presenting, let the GS thread finish what it already has, and only then
	// drop the interface (SetHWRenderInterface waits out a submit that is
	// already inside the wrapper).
#ifdef ENABLE_VULKAN
	VKLibretro::AbortPacing();
#endif
	s_context_ready.store(false, std::memory_order_release);
	if (MTGS::IsOpen())
	{
		std::atomic_bool gs_drained{false};
		MTGS::RunOnGSThread([&gs_drained]() { gs_drained.store(true, std::memory_order_release); });
		for (int i = 0; i < 1000 && !gs_drained.load(std::memory_order_acquire); i++)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
#ifdef ENABLE_VULKAN
	VKLibretro::SetHWRenderInterface(nullptr);
#ifdef HAVE_PARALLEL_GS
	if (s_parallel_gs)
		ParallelGSRenderer::SetHWRenderInterface(nullptr);
#endif
#endif
}

#ifdef ENABLE_OPENGL
//////////////////////////////////////////////////////////////////////////
// OpenGL context handoff.
//
// There is no retro_hw_render_interface for GL to ask the frontend for: its
// context_reset, running on the frontend thread with the context current, is
// the only moment the core can see that context at all. Grab it there; the GS
// thread then builds a context sharing its objects (GLLibretro) and the CPU
// thread is released to boot the VM against it.
//////////////////////////////////////////////////////////////////////////

static void OnGLContextReset(void)
{
#ifdef __SWITCH2__
	GLLibretro::GetFrontendProcAddress = s_gl_hw_render.get_proc_address;
#endif
	Error error;
	if (!GLLibretro::CaptureFrontendContext(&error))
	{
		// Nothing to share from, so drop to the readback path: the GL device
		// will bring up a surfaceless context of its own and the frame comes
		// back through the CPU. Slower, but it boots — leaving s_context_ready
		// clear here would park the CPU thread on a context that never arrives.
		Console.ErrorFmt("Failed to capture the frontend's GL context: {}", error.GetDescription());
		Console.Error("  Falling back to the readback present path.");
		GLLibretro::Active = false;
		s_hw_render = HWRender::None;
		GSLibretro::Active = false;
		GSSetFramebufferReadback(&FramebufferReadbackCallback, MAX_WIDTH, MAX_HEIGHT);
		s_context_ready.store(true, std::memory_order_release);
		return;
	}

	// Second time through: the frontend destroyed its context and built a new
	// one (its fullscreen toggle does exactly that), so every GL object the GS
	// holds belongs to a share group nothing can reach any more. The device has
	// to be rebuilt against the new context — but NOT from here.
	//
	// This callback runs part-way through the frontend rebuilding its video
	// driver, with its thread inside EGL. Recreating the device means the GS
	// thread calls eglMakeCurrent to drop its old context, which blocks on the
	// same driver-wide lock the frontend thread is holding; waiting here for
	// the GS thread to finish therefore deadlocks the two against each other
	// (observed: GS thread parked in GLContextEGL::DoneCurrent, frontend parked
	// in this callback). Flag it instead and let retro_run do the work, once
	// the frontend is back in its normal frame loop and out of EGL.
	if (s_gl_context_seen)
		s_gl_needs_reopen.store(true, std::memory_order_release);

	s_gl_context_seen = true;
	s_gl_present_fbo = 0;

	s_context_ready.store(true, std::memory_order_release);
}

static void OnGLContextDestroy(void)
{
	// Runs on the frontend thread, before the frontend destroys its context,
	// while the GS thread keeps going. Stop the handoff first so the GS thread
	// can't park waiting for a retro_run that is not coming, then have it let
	// go of its own context.
	//
	// That last part has to happen HERE, and not when the device is torn down
	// later. The GS thread's context shares an EGL display with the frontend's,
	// and the frontend ends by calling eglTerminate on it — after which every
	// handle the GS thread holds points into freed driver state, and simply
	// unbinding the context segfaults inside Mesa (observed: SIGSEGV in
	// eglMakeCurrent, from GSDeviceOGL::Destroy). This is the last moment those
	// handles are still good.
	GLLibretro::AbortPacing();
	s_context_ready.store(false, std::memory_order_release);
	if (MTGS::IsOpen())
	{
		std::atomic_bool gs_released{false};
		MTGS::RunOnGSThread([&gs_released]() {
			// Retire the queued primitives first. GSreopen() would flush them
			// itself, but that runs after the context is gone, and a draw
			// issued then writes through a vertex buffer whose mapping went
			// with it (SIGSEGV in IASetVertexBuffer). Here the context is
			// still live and the draws land normally.
			if (g_gs_renderer)
				g_gs_renderer->Flush(GSState::GSFlushReason::GSREOPEN);

			if (g_gs_device && g_gs_device->GetRenderAPI() == RenderAPI::OpenGL)
				static_cast<GSDeviceOGL*>(g_gs_device.get())->AbandonContext(true);
			gs_released.store(true, std::memory_order_release);
		});
		for (int i = 0; i < 2000 && !gs_released.load(std::memory_order_acquire); i++)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		if (!gs_released.load(std::memory_order_acquire))
			Console.Error("GL: The GS thread did not let go of its context in time.");
	}

	// The FBO went with the context; a new one gets made against whatever
	// context_reset hands over next.
	s_gl_present_fbo = 0;
	GLLibretro::ReleaseFrontendContext();
}
#endif // ENABLE_OPENGL

//////////////////////////////////////////////////////////////////////////
// libretro entry points
//////////////////////////////////////////////////////////////////////////

void retro_set_environment(retro_environment_t cb)
{
	s_environ_cb = cb;

	bool no_game = true;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);

	retro_log_callback log_cb{};
	if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log_cb))
		s_log_cb = log_cb.log;

	// Has to happen before anything touches a file - on Android the content,
	// and possibly the system and save directories too, are only reachable
	// through the frontend.
	InitializeVFS(cb);

	RegisterCoreOptions();
}

void retro_set_video_refresh(retro_video_refresh_t cb) { s_video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) {}
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { s_audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { s_input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { s_input_state_cb = cb; }

unsigned retro_api_version(void)
{
	return RETRO_API_VERSION;
}

void retro_get_system_info(struct retro_system_info* info)
{
	std::memset(info, 0, sizeof(*info));
	info->library_name = "PCEE2";
	info->library_version = GIT_REV;
	info->valid_extensions = "iso|chd|cue|m3u|cso|zso|gz|bin|mdf|nrg|elf|irx|gs|acgame";
	info->need_fullpath = true;
	info->block_extract = true;
}

void retro_get_system_av_info(struct retro_system_av_info* info)
{
	const u32 fps_bits = s_vm_fps_bits.load(std::memory_order_acquire);
	const float fps = fps_bits ? std::bit_cast<float>(fps_bits) : 59.94f;

	std::memset(info, 0, sizeof(*info));
	// On a HW-render path the geometry is the native resolution rather than the
	// canvas, for the reasons in SyncHWRenderGeometry; before the first frame
	// there is no native size to report yet and the configured output stands in.
	const u64 native = HWRenderActive() ? GSLibretro::NativeSize.load(std::memory_order_acquire) : 0;
	info->geometry.base_width = native ? static_cast<u32>(native >> 32) :
										 s_out_width.load(std::memory_order_acquire);
	info->geometry.base_height = native ? static_cast<u32>(native & 0xffffffffu) :
										  s_out_height.load(std::memory_order_acquire);
	// Reserve the full range up front so we can change scale during play
	// without renegotiating the graphics context.
	info->geometry.max_width = HWRenderActive() ? GSLibretro::kMaxCanvasWidth : MAX_WIDTH;
	info->geometry.max_height = HWRenderActive() ? GSLibretro::kMaxCanvasHeight : MAX_HEIGHT;
	const u32 aspect_bits = s_aspect_bits.load(std::memory_order_acquire);
	info->geometry.aspect_ratio = aspect_bits ? std::bit_cast<float>(aspect_bits) : (4.0f / 3.0f);
	info->timing.fps = static_cast<double>(fps);
	info->timing.sample_rate = static_cast<double>(s_audio_sample_rate.load(std::memory_order_acquire));
}

void retro_init(void)
{
	// Both of these are idempotent, and retro_deinit takes them back down in
	// the reverse order, so a frontend cycling retro_deinit/retro_init ends up
	// with the same chain (page fault handler in front, crash handler behind
	// it) rather than one clobbering the other.
	CrashHandler::Install();

	static bool s_atexit_registered = false;
	if (!s_atexit_registered)
	{
		std::atexit(&ShutdownCoreAtExit);
		s_atexit_registered = true;
	}

	Log::SetHostOutputLevel(LOGLEVEL_INFO, &HostLogCallback);

	// The upstream PCSX2 version and the commit of this repository the core was
	// built from, so a tester's log says which build it came from
	Console.WriteLnFmt("pcee2 libretro core {}, built from commit {:.9}", GIT_REV, GIT_HASH);

	LogVFSStatus();
}

void retro_deinit(void)
{
	// Stop the CPU thread completely: leaving anything running past deinit
	// breaks the frontend's process teardown on Windows (threads are killed
	// before DLL atexit handlers run, deadlocking joins under the loader
	// lock). The idempotent signal-handler installs make the next
	// retro_init/load cycle safe again.
	if (s_cpu_thread.joinable())
	{
		{
			std::unique_lock lock(s_session_mutex);
			s_exit_requested = true;
		}
		s_session_cv.notify_all();

		// The exit request is only looked at between sessions. If we are called
		// without retro_unload_game() having wound one down, the CPU thread is
		// parked in PumpMessagesOnCPUThread() waiting for a run token nobody is
		// going to post, and the join below would wait on it forever. Break the
		// pacing handshake too, so that park always has a way out.
		s_running.store(false, std::memory_order_release);
		{
			std::unique_lock lock(s_frame_mutex);
			s_run_token = true;
		}
		s_frame_cv.notify_all();

		s_cpu_thread.join();
		{
			std::unique_lock lock(s_session_mutex);
			s_exit_requested = false;
		}
	}

	// MTVU's VU1 thread is a second background thread the core owns, and
	// nothing has joined it up to this point - the CPU thread above only ever
	// waits on it (WaitVU()), it never closes it. Left alone, the only thing
	// that would ever join it is VU_Thread's own destructor, and for the
	// global `vu1Thread` that lives in this DLL, that destructor only runs at
	// DLL_PROCESS_DETACH inside FreeLibrary() - under the loader lock. That is
	// exactly the deadlock class this function was already patched to avoid
	// for the CPU thread (see the pacing-handshake break above): a frontend
	// that calls retro_deinit() and then unloads the module joins the VU1 thread
	// from within DllMain, and the VU1 thread's own exit can need that same
	// lock to come back. Close it here instead, while we're still safely
	// outside FreeLibrary().
	vu1Thread.Close();

#ifdef HAVE_PARALLEL_GS
	// paraLLEl-GS's Vulkan context, while this library is still loaded: the
	// frontend's destroy_device callback would only come after the unload
	ParallelGSRenderer::ReleaseContext();
#endif

	// Hand the process' fault handling back to the frontend. Nothing of ours
	// runs from here on, and the frontend unloads this module while it keeps
	// going: a SIGSEGV/exception filter still pointing in here would report the
	// frontend's own crashes as ours - writing a dump of an address space that
	// was the size of a PS2 - and, after the unload, jump into freed code.
	// Reverse order of retro_init: the page fault handler chains to the crash
	// handler, so it has to be taken down first.
	PageFaultHandler::Uninstall();
	CrashHandler::Uninstall();
}

// Cue sheets and m3u playlists both name their files relative to themselves.
// Composing "directory of the list" + "name in the list" is a guess: Redump
// sheets routinely disagree with the file's actual case, which only bites on a
// case-sensitive filesystem, and a frontend serving the list over Android's
// SAF hands us a path whose siblings we cannot spell at all. So fall back to
// the directory listing and match without regard to case - FindFiles() goes
// through the same VFS hooks that read the list, so wherever the list itself
// could be opened, the files it names can be found.
static std::string ResolveSiblingFile(const std::string_view dir, const std::string_view name)
{
	// Lists authored on Windows spell the separator as a backslash, which is a
	// path separator nowhere else.
	std::string relative(name);
	std::replace(relative.begin(), relative.end(), '\\', '/');

	std::string path = Path::IsAbsolute(relative) ? relative : Path::Combine(dir, relative);
	if (FileSystem::FileExists(path.c_str()))
		return path;

	const std::string_view wanted = Path::GetFileName(relative);
	FileSystem::FindResultsArray results;
	if (FileSystem::FindFiles(std::string(dir).c_str(), "*", FILESYSTEM_FIND_FILES, &results))
	{
		for (const FILESYSTEM_FIND_DATA& fd : results)
		{
			if (StringUtil::compareNoCase(Path::GetFileName(fd.FileName), wanted))
				return fd.FileName;
		}
	}

	// Nothing matched - hand back the composed path so the caller can name it.
	return path;
}

// Redump dumps the PS2's CD-ROM titles - and most demo discs - as a cue sheet
// plus one or more binary tracks, so that is what a lot of libraries hold.
// CDVD has no cue parser (it opens the image directly, auto-detecting 2048,
// 2352 and 2448 byte sectors), so resolve the sheet here and boot the file its
// data track lives in. Audio tracks are lost in the process, which is no worse
// than the same disc converted to CHD: the ISO path reports a single-track TOC
// for every image format it supports.
static std::string ResolveCueSheet(const std::string& cue_path)
{
	const std::optional<std::string> sheet = FileSystem::ReadFileToString(cue_path.c_str());
	if (!sheet.has_value())
	{
		Console.Error(fmt::format("Failed to read cue sheet '{}'.", cue_path));
		return {};
	}

	// FILE "<name>" <format>, then the TRACK lines that belong to it. The
	// first data track is the one to boot; the first file is the fallback for
	// sheets whose first track is audio and which we therefore cannot serve
	// properly anyway.
	std::string_view first_file;
	std::string_view current_file;
	std::string_view data_file;
	for (const std::string_view line : StringUtil::SplitString(sheet.value(), '\n'))
	{
		const std::string_view trimmed = StringUtil::StripWhitespace(line);
		if (StringUtil::StartsWithNoCase(trimmed, "FILE"))
		{
			const std::string_view::size_type open_quote = trimmed.find('"');
			const std::string_view::size_type close_quote =
				(open_quote != std::string_view::npos) ? trimmed.find('"', open_quote + 1) : std::string_view::npos;
			if (close_quote == std::string_view::npos)
				continue;

			current_file = trimmed.substr(open_quote + 1, close_quote - open_quote - 1);
			if (first_file.empty())
				first_file = current_file;
		}
		else if (StringUtil::StartsWithNoCase(trimmed, "TRACK") && data_file.empty())
		{
			// "TRACK 01 MODE1/2352" - anything but AUDIO carries the filesystem.
			if (trimmed.find("AUDIO") == std::string_view::npos)
				data_file = current_file;
		}
	}

	const std::string_view chosen = data_file.empty() ? first_file : data_file;
	if (chosen.empty())
	{
		Console.Error(fmt::format("Cue sheet '{}' names no track file.", cue_path));
		return {};
	}

	const std::string path = ResolveSiblingFile(Path::GetDirectory(cue_path), chosen);
	if (!FileSystem::FileExists(path.c_str()))
	{
		Console.Error(fmt::format("Cue sheet '{}' points at '{}', which does not exist.", cue_path, path));
		return {};
	}

	Console.WriteLnFmt("Cue sheet '{}': booting track file '{}'.", cue_path, path);
	return path;
}

// The frontend hands us whatever the user picked; everything except a cue
// sheet goes to the VM as-is.
static std::string ResolveContentPath(const char* path)
{
	if (StringUtil::compareNoCase(Path::GetExtension(path), "cue"))
	{
		std::string resolved = ResolveCueSheet(path);
		if (!resolved.empty())
			return resolved;
	}

	return path;
}

// ---------------------------------------------------------------- disc list
//
// Multi-disc games are shipped as an m3u playlist naming one image per line.
// RetroArch can expand those itself through add_image_index/replace_image_index,
// but only for a core that offers the disk control interface, and a playlist
// handed straight to the core has to work too - so parse it here and let the
// same list serve both.

// One image path per line, relative to the playlist. Blank lines are skipped,
// and so are comments, which is where RetroArch keeps its own #EXTM3U tags.
static std::vector<std::string> ParseM3U(const std::string& m3u_path)
{
	std::vector<std::string> entries;

	const std::optional<std::string> list = FileSystem::ReadFileToString(m3u_path.c_str());
	if (!list.has_value())
	{
		Console.Error(fmt::format("Failed to read playlist '{}'.", m3u_path));
		return entries;
	}

	const std::string_view dir = Path::GetDirectory(m3u_path);
	for (const std::string_view line : StringUtil::SplitString(list.value(), '\n'))
	{
		const std::string_view trimmed = StringUtil::StripWhitespace(line);
		if (trimmed.empty() || trimmed.front() == '#')
			continue;

		std::string path = ResolveSiblingFile(dir, trimmed);
		if (!FileSystem::FileExists(path.c_str()))
		{
			Console.Error(fmt::format("Playlist '{}' names '{}', which does not exist - skipping it.", m3u_path, path));
			continue;
		}

		entries.push_back(std::move(path));
	}

	return entries;
}

// Swaps the disc in a running VM. ChangeDisc() drives the tray state the game
// watches for a media change, so one call per swap is the whole story.
static bool InsertDisc(unsigned index)
{
	if (index >= s_discs.size())
		return false;

	// Nothing is booted yet during retro_load_game - the index picked there is
	// what boots, and there is no VM to swap under.
	if (!s_running.load(std::memory_order_acquire) || !VMManager::HasValidVM())
		return true;

	const std::string path = s_discs[index].boot_path;
	bool changed = false;
	Host::RunOnCPUThread([&changed, &path]() { changed = VMManager::ChangeDisc(CDVD_SourceType::Iso, path); }, true);
	return changed;
}

static bool DiskSetEjectState(bool ejected)
{
	if (s_discs.empty())
		return false;

	if (ejected == s_disc_ejected)
		return true;

	s_disc_ejected = ejected;

	// Closing the tray is where the swap happens. Opening it is left alone on
	// purpose: ChangeDisc() already opens and closes the tray for the guest, so
	// removing the disc here as well would show it two media changes for one.
	return ejected ? true : InsertDisc(s_disc_index);
}

static bool DiskGetEjectState()
{
	return s_disc_ejected;
}

static unsigned DiskGetImageIndex()
{
	return s_disc_index;
}

static bool DiskSetImageIndex(unsigned index)
{
	if (index >= s_discs.size())
		return false;

	s_disc_index = index;

	// The frontend ejects, picks, then closes, and the disc goes in on close.
	// Should it pick with the tray shut, honour that straight away.
	return s_disc_ejected ? true : InsertDisc(index);
}

static unsigned DiskGetNumImages()
{
	return static_cast<unsigned>(s_discs.size());
}

static bool DiskReplaceImageIndex(unsigned index, const struct retro_game_info* info)
{
	if (index >= s_discs.size())
		return false;

	// A null info means "drop this entry", which is how a frontend shortens the
	// list it built with add_image_index.
	if (!info || !info->path)
	{
		s_discs.erase(s_discs.begin() + index);
		if (s_disc_index >= s_discs.size() && !s_discs.empty())
			s_disc_index = static_cast<unsigned>(s_discs.size() - 1);
		return true;
	}

	s_discs[index].path = info->path;
	s_discs[index].boot_path = ResolveContentPath(info->path);
	return true;
}

static bool DiskAddImageIndex()
{
	s_discs.emplace_back();
	return true;
}

// Called before retro_load_game with the disc the frontend last had inserted.
static bool DiskSetInitialImage(unsigned index, const char* path)
{
	s_disc_initial_index = index;
	s_disc_initial_path = path ? path : "";
	return true;
}

static bool CopyOut(std::string_view text, char* s, size_t len)
{
	if (!s || len == 0)
		return false;

	const size_t count = std::min(text.size(), len - 1);
	std::memcpy(s, text.data(), count);
	s[count] = 0;
	return true;
}

static bool DiskGetImagePath(unsigned index, char* s, size_t len)
{
	if (index >= s_discs.size())
		return false;

	return CopyOut(s_discs[index].path, s, len);
}

static bool DiskGetImageLabel(unsigned index, char* s, size_t len)
{
	if (index >= s_discs.size())
		return false;

	// The file name without its extension - "Game (Disc 2)" reads better in the
	// disc menu than the whole path does.
	return CopyOut(Path::GetFileTitle(s_discs[index].path), s, len);
}

static void RegisterDiskControl()
{
	static const struct retro_disk_control_ext_callback ext = {
		&DiskSetEjectState,
		&DiskGetEjectState,
		&DiskGetImageIndex,
		&DiskSetImageIndex,
		&DiskGetNumImages,
		&DiskReplaceImageIndex,
		&DiskAddImageIndex,
		&DiskSetInitialImage,
		&DiskGetImagePath,
		&DiskGetImageLabel,
	};
	if (s_environ_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE, (void*)&ext))
		return;

	// Pre-1.7.6 frontends only know the original interface, which has no labels
	// and cannot restore the disc that was in the drive last time.
	static const struct retro_disk_control_callback legacy = {
		&DiskSetEjectState,
		&DiskGetEjectState,
		&DiskGetImageIndex,
		&DiskSetImageIndex,
		&DiskGetNumImages,
		&DiskReplaceImageIndex,
		&DiskAddImageIndex,
	};
	s_environ_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE, (void*)&legacy);
}

// Clears only the libretro-facing disc list state. PCSX2's CDVD/NoDisc state
// remains owned by VMManager and is intentionally not touched here.
static void ResetDiscList()
{
	s_discs.clear();
	s_disc_index = 0;
	s_disc_ejected = false;
}

// Fills the disc list from whatever the frontend loaded and returns the image
// to boot, or an empty string if there is nothing bootable in it.
static std::string BuildDiscList(const char* content_path)
{
	ResetDiscList();

	if (StringUtil::compareNoCase(Path::GetExtension(content_path), "m3u"))
	{
		for (std::string& entry : ParseM3U(content_path))
		{
			DiscImage disc;
			disc.boot_path = ResolveContentPath(entry.c_str());
			disc.path = std::move(entry);
			s_discs.push_back(std::move(disc));
		}

		if (s_discs.empty())
		{
			Console.Error(fmt::format("Playlist '{}' holds no usable image.", content_path));
			return {};
		}

		// Restore the disc the frontend had inserted when it last ran this
		// playlist. The path is checked because the list may have been edited
		// since, in which case the index means something else now.
		if (s_disc_initial_index < s_discs.size() &&
			(s_disc_initial_path.empty() || s_disc_initial_path == s_discs[s_disc_initial_index].path))
		{
			s_disc_index = s_disc_initial_index;
		}

		Console.WriteLnFmt("Playlist '{}': {} disc(s), booting #{} ('{}').", content_path, s_discs.size(),
			s_disc_index + 1, s_discs[s_disc_index].path);
	}
	else
	{
		// Single image, but still offered through the disk control interface:
		// that is what lets a frontend build its own playlist on top of it.
		DiscImage disc;
		disc.path = content_path;
		disc.boot_path = ResolveContentPath(content_path);
		s_discs.push_back(std::move(disc));
	}

	return s_discs[s_disc_index].boot_path;
}

// Defined with the audio output below; declared here because retro_load_game
// registers it before that point in the file.
static void RETRO_CALLCONV AudioBufferStatus(bool active, unsigned occupancy, bool underrun_likely);

bool retro_load_game(const struct retro_game_info* game)
{
	// Each game pads with silence until its own first sound (see OutputAudio).
	s_audio_frames_output.store(0, std::memory_order_relaxed);
	s_audio_owed = 0.0;

	// No content means boot the BIOS. A frontend signals that with a null
	// info pointer, but not every one of them does: some hand over a zeroed
	// retro_game_info instead, and an empty path there means the same thing,
	// not a load to refuse.
	const bool no_content = (game == nullptr) || !game->path || game->path[0] == '\0';
	s_arcade_content = !no_content && StringUtil::EndsWithNoCase(game->path, ".acgame");

	enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!s_environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
	{
		Console.Error("XRGB8888 pixel format not supported by frontend.");
		return false;
	}

	// Ask to be told how full the frontend's audio buffer is. Not every
	// frontend answers, and one that does not leaves the core behaving as it
	// did before, which is why OutputAudio only acts on the figure once it has
	// actually been given one.
	{
		struct retro_audio_buffer_status_callback audio_status{AudioBufferStatus};
		if (!s_environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, &audio_status))
			Console.WriteLn("libretro: the frontend does not report audio buffer status");
	}

	if (!InitializeConfig(no_content ? nullptr : game->path))
		return false;

	// Decide the present path before SettingsOverride (which wires the readback
	// callback only when we're NOT on a HW-render path). Which one we get
	// follows the renderer the user picked in the frontend; the software
	// renderer has nothing on the GPU to hand over, and PCEE2_READBACK=1 forces
	// the readback path for A/B testing.
	{
		retro_variable var = {"pcsx2_renderer", nullptr};
#if defined(ENABLE_VULKAN)
		const char* const fallback_renderer = "vulkan";
#elif defined(ENABLE_OPENGL)
		const char* const fallback_renderer = "opengl";
#else
		const char* const fallback_renderer = "software";
#endif
		const char* const renderer =
			(s_environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) ? var.value : fallback_renderer;
		s_metal_device = false;
		if (std::getenv("PCEE2_READBACK"))
			s_hw_render = HWRender::None;
#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
		else if (std::strcmp(renderer, "metal") == 0 || std::strcmp(renderer, "metal-gl") == 0)
		{
			s_hw_render = HWRender::None;
			s_metal_device = true;
			if (std::strcmp(renderer, "metal-gl") == 0 && !RequestMetalGL())
				return false;
		}
#endif
#ifdef PCSX2_SPLIT_CODE
		// The software renderer has no device of its own to present with there: the only context is
		// the frontend's.
		else if (std::strcmp(renderer, "opengl") == 0 || std::strcmp(renderer, "software") == 0)
#else
		else if (std::strcmp(renderer, "opengl") == 0)
#endif
			s_hw_render = HWRender::OpenGL;
		else if (std::strcmp(renderer, "software") != 0)
			s_hw_render = HWRender::Vulkan;
#ifdef HAVE_PARALLEL_GS
		s_parallel_gs = s_hw_render == HWRender::Vulkan && std::strcmp(renderer, "parallel-gs") == 0;
#endif
	}

#ifndef ENABLE_OPENGL
	if (s_hw_render == HWRender::OpenGL)
	{
		// The renderer option offers OpenGL only where it was built in, so this
		// means a stale option value from a build that had it.
		Console.Warning("This build has no OpenGL renderer; falling back to readback present.");
		s_hw_render = HWRender::None;
	}
#endif

#ifdef ENABLE_VULKAN
	if (s_hw_render == HWRender::Vulkan)
	{
		static struct retro_hw_render_callback hw_render = {};
		hw_render.context_type = RETRO_HW_CONTEXT_VULKAN;
		hw_render.version_major = 1;
		hw_render.version_minor = 1;
		hw_render.context_reset = OnContextReset;
		hw_render.context_destroy = OnContextDestroy;
		hw_render.cache_context = true;
		if (!s_environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render))
		{
			Console.Warning("Frontend refused Vulkan HW context; falling back to readback present.");
			s_hw_render = HWRender::None;
		}
		else
		{
			// v2 where the frontend has it: create_device2, with the frontend's
			// device wrapper. A frontend that only knows v1 is told version 1,
			// and calls create_device. create_instance is set only on macOS, where
			// it is the one place MoltenVK's settings can go on the instance;
			// elsewhere the frontend makes the instance, as it always did here.
			struct retro_hw_render_context_negotiation_interface support = {
				RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN, 0};
			unsigned version = 1;
			if (s_environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support) &&
				support.interface_version >= 2)
				version = 2;
#ifdef HAVE_PARALLEL_GS
			// paraLLEl-GS makes the instance and the device itself, through
			// create_instance and create_device2, so it needs v2.
			if (s_parallel_gs && version < 2)
			{
				Console.Warning("paraLLEl-GS needs Vulkan context negotiation v2, which the frontend does not have; "
								"using the Vulkan renderer.");
				s_parallel_gs = false;
			}
			if (s_parallel_gs)
			{
				Console.WriteLn("Vulkan context negotiation interface v2 (paraLLEl-GS)");
				s_environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE,
					(void*)ParallelGSRenderer::NegotiationInterface());
				VKLibretro::Active = true;
				s_context_ready.store(false, std::memory_order_release);
			}
			else
#endif
			{
				static struct retro_hw_render_context_negotiation_interface_vulkan neg_iface = {};
				neg_iface.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
				neg_iface.interface_version = version;
				neg_iface.get_application_info = GetVulkanApplicationInfo;
				neg_iface.create_device = CreateVulkanDevice;
				neg_iface.destroy_device = nullptr;
#ifdef __APPLE__
				neg_iface.create_instance = version >= 2 ? CreateVulkanInstance : nullptr;
#else
				neg_iface.create_instance = nullptr;
#endif
				neg_iface.create_device2 = version >= 2 ? CreateVulkanDevice2 : nullptr;
				Console.WriteLn("Vulkan context negotiation interface v%u", version);
				s_environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, (void*)&neg_iface);

				Error vk_error;
				if (!Vulkan::IsVulkanLibraryLoaded() && !Vulkan::LoadVulkanLibrary(&vk_error))
				{
					Console.Error(fmt::format("LoadVulkanLibrary: {}", vk_error.GetDescription()));
					return false;
				}
				VKLibretro::InstallWraps();
				VKLibretro::Active = true;
				s_context_ready.store(false, std::memory_order_release);
			}
		}
	}
#endif

#ifdef ENABLE_OPENGL
	if (s_hw_render == HWRender::OpenGL)
	{
		// A shared context is the whole basis of the GL path: the GS thread
		// needs a context of its own, and the only way to get one that can
		// hand textures to the frontend is for the frontend's context to be
		// shareable in the first place.
		if (!s_environ_cb(RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT, nullptr))
			Console.Warning("Frontend does not advertise shared HW contexts; trying anyway.");

		// Desktop GL first, GL ES second: the GS renderer is happier on desktop
		// GL (dual-source blending and clip control are core there, extensions
		// at best on ES), but a mobile or embedded frontend has only ES to
		// offer and refuses the desktop request outright. PCEE2_GLES=1 flips
		// the order, for testing and for drivers whose desktop GL is worse than
		// their ES.
#ifdef __SWITCH2__
		const bool prefer_gles = true; // RetroArch there has GLES only
#else
		const bool prefer_gles = (std::getenv("PCEE2_GLES") != nullptr);
#endif
		static constexpr struct
		{
			unsigned context_type;
			unsigned major, minor;
			const char* name;
		} kGLContexts[] = {
			{RETRO_HW_CONTEXT_OPENGL_CORE, 3, 3, "OpenGL 3.3 core"},
			{RETRO_HW_CONTEXT_OPENGLES3, 3, 2, "OpenGL ES 3.2"},
		};

		s_gl_hw_render = {};
		s_gl_hw_render.context_reset = OnGLContextReset;
		s_gl_hw_render.context_destroy = OnGLContextDestroy;
		// The GS renders into a texture and retro_run blits it; the frontend's
		// framebuffer never needs a depth or stencil attachment of its own.
		s_gl_hw_render.depth = false;
		s_gl_hw_render.stencil = false;
		s_gl_hw_render.bottom_left_origin = true;
		// Deliberately false, and it matters more than it looks. Asking
		// RetroArch to preserve the context makes it skip context_destroy when
		// it rebuilds its video driver anyway — and context_destroy is the only
		// notice that arrives while the context is still usable. Without it the
		// GS thread's context can never be released (see the comment there),
		// so the picture is stuck until the content is reloaded. Saying the
		// context is expendable gets the callback, and with it a clean rebuild.
		s_gl_hw_render.cache_context = false;

		bool got_context = false;
		for (int i = 0; i < 2 && !got_context; i++)
		{
			const auto& want = kGLContexts[prefer_gles ? (1 - i) : i];
			s_gl_hw_render.context_type = static_cast<retro_hw_context_type>(want.context_type);
			s_gl_hw_render.version_major = want.major;
			s_gl_hw_render.version_minor = want.minor;
			if (s_environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &s_gl_hw_render))
			{
				Console.WriteLnFmt("Frontend gave us a {} context.", want.name);
				got_context = true;
			}
			else
			{
				Console.WarningFmt("Frontend refused a {} context.", want.name);
			}
		}

		if (!got_context)
		{
			Console.Warning("No OpenGL HW context available; falling back to readback present.");
			s_hw_render = HWRender::None;
		}
		else
		{
			GLLibretro::Active = true;
			s_context_ready.store(false, std::memory_order_release);
		}
	}
#endif

	// Tells the present path there is no window behind it, whichever API ends
	// up driving it.
	GSLibretro::Active = HWRenderActive();

	ReadCoreOptions(true);
	SettingsOverride();

	SPU2::CustomOutputStreamFactory = &CreateLibretroAudioStream;
	InputManager::SetPadVibrationCallback(&PadVibrationCallback);
	for (auto& r : s_pad_rumble)
		r.store(0, std::memory_order_relaxed);
	s_environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &s_rumble_interface);

	s_boot_params = VMBootParameters();
	if (no_content)
	{
		ResetDiscList();
	}
	else
	{
		s_boot_params.filename = BuildDiscList(game->path);
		if (s_boot_params.filename.empty())
			return false;
	}

	RegisterDiskControl();

	{
		std::unique_lock lock(s_frame_mutex);
		s_run_token = false;
		s_run_seq = 0;
		s_taken_seq = 0;
		s_done_seq = 0;
		s_boot_error.clear();
		s_session_ended = false;
		s_frame_width = 0;
		s_frame_height = 0;
		s_frame_serial = 0;
		s_frame_serial_seen = 0;
	}
	s_hw_frame_seen = false;

	// Wired for every present path - the readback one included, which also has
	// nothing to hand over for a dropped frame.
	s_duplicate_frames.store(0, std::memory_order_release);
	GSSetDuplicateFrameCallback(&DuplicateFrameCallback);

	bool can_dupe = false;
	if (s_environ_cb && s_environ_cb(RETRO_ENVIRONMENT_GET_CAN_DUPE, &can_dupe) && !can_dupe)
		Console.Warning("PCSX2: Frontend reports RETRO_ENVIRONMENT_GET_CAN_DUPE = false; explicit frame duplication may not work.");

	s_running.store(true, std::memory_order_release);
	{
		std::unique_lock lock(s_session_mutex);
		s_boot_requested = true;
		s_session_active = true;
	}
	if (!s_cpu_thread.joinable())
		s_cpu_thread = std::thread(CPUThreadMain);
	s_session_cv.notify_all();

	// The frontend calls the negotiation create_device (which opens MTGS) after
	// this returns; it depends on CPUThreadInitialize having run. Wait for it so
	// the two threads don't race on the CPU-thread global setup. (GL has no
	// negotiation step: its context_reset only captures the context, and the
	// CPU thread opens MTGS itself once it sees that happen.)
	if (s_hw_render == HWRender::Vulkan)
	{
		while (!s_cpu_thread_initialized.load(std::memory_order_acquire))
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return true;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info* info, size_t num_info)
{
	return false;
}

void retro_unload_game(void)
{
	s_arcade_crosshair = -1;
	if (!s_cpu_thread.joinable())
		return;

	// The frontend replays the last set_image indefinitely (menu background,
	// duped frames) — retract it and wait for the GPU before the VM teardown
	// below destroys the textures it points at. Abort pacing first so the GS
	// thread can't stay parked in PublishFrame.
#ifdef ENABLE_VULKAN
	if (s_hw_render == HWRender::Vulkan)
	{
		VKLibretro::AbortPacing();
		if (auto* vulkan = static_cast<retro_hw_render_interface_vulkan*>(VKLibretro::GetHWRenderInterface()))
		{
			vulkan->set_image(vulkan->handle, nullptr, 0, nullptr, vulkan->queue_index);
			vulkan->wait_sync_index(vulkan->handle);
		}
	}
#endif

#ifdef ENABLE_OPENGL
	// GL hands over a texture retro_run copies out of, so there is nothing for
	// the frontend to keep replaying — just stop the handoff before the VM
	// teardown deletes the textures the last published frame points at.
	else if (s_hw_render == HWRender::OpenGL)
	{
		GLLibretro::AbortPacing();
	}
#endif

	s_running.store(false, std::memory_order_release);
	if (VMManager::HasValidVM())
		VMManager::SetState(VMState::Stopping);

	// release the CPU thread if it's blocked waiting for a run token
	{
		std::unique_lock lock(s_frame_mutex);
		s_run_token = true;
		s_frame_cv.notify_all();
	}

	// wait for the session to wind down; the CPU thread itself stays alive
	// for the next retro_load_game
	{
		std::unique_lock lock(s_session_mutex);
		s_session_cv.wait(lock, []() { return !s_session_active; });
	}

	s_audio_stream = nullptr;
	GSSetDuplicateFrameCallback(nullptr);
	if (!HWRenderActive())
		GSSetFramebufferReadback(nullptr, 0, 0);

#ifdef ENABLE_VULKAN
	if (s_hw_render == HWRender::Vulkan)
	{
		VKLibretro::Shutdown();
		VKLibretro::Active = false;
	}
#endif

#ifdef ENABLE_OPENGL
	if (s_hw_render == HWRender::OpenGL)
	{
		GLLibretro::Shutdown();
		GLLibretro::Active = false;
		s_gl_context_seen = false;
		s_gl_present_fbo = 0;
	}
#endif
	if (HWRenderActive())
	{
		s_hw_render = HWRender::None;
		s_context_ready.store(false, std::memory_order_release);
	}
#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
	if (MetalGL::Active)
		MetalGL::Shutdown();
#endif
	GSLibretro::Active = false;
	s_hw_geom_width = 0;
	s_hw_geom_height = 0;
	s_memory_map_sent = false;
}

void retro_reset(void)
{
	if (!s_running.load(std::memory_order_acquire))
		return;

	// VMManager::Reset() only *requests* a reset from here: called while the
	// VM is Running (always, since this can only run against a live session),
	// it just flags VMState::Resetting and returns immediately - see its own
	// comment ("we tell the rec to exit execution, _then_ reset"). The actual
	// reset (hwReset(), SPU2::Reset(), ...) only happens once something calls
	// VMManager::Reset() again while state == Resetting; every other PCSX2
	// frontend's main loop has a case for that (see QtHost's `case
	// VMState::Resetting: VMManager::Reset(); continue;`) and drives the real
	// reset from there. CPUThreadMain() below does the same now - that's
	// also where s_audio_stream_mutex actually needs to be held (see its
	// declaration, above OutputAudio()), not here: locking around *this*
	// call only serializes the flag-set against its own caller, and the real
	// teardown/rebuild of the audio stream happens later, back in
	// CPUThreadMain(), on the CPU thread's own schedule.
	//
	// block=true still matters on its own merits (matches ChangeDiscIndex):
	// it stops retro_reset() from returning - and a second reset or a
	// save-state op from being accepted - before the request has even been
	// queued.
	Host::RunOnCPUThread([]() { VMManager::Reset(); }, true);
}

// Translate libretro joypad/analog state into DualShock2 binds. Called at the
// start of retro_run(), while the CPU thread is parked, so Pad state writes
// don't race the SIO reads.
// Namco System 246/256: the RetroPads and lightguns drive the board's JVS I/O
// instead of the PS2 pads. Each game's buttons come with the PS2 pad button
// its home port used, and that is the RetroPad button they get here.
static int RetroIdForGeneric(GenericInputBinding g)
{
	switch (g)
	{
		case GenericInputBinding::DPadUp:    return RETRO_DEVICE_ID_JOYPAD_UP;
		case GenericInputBinding::DPadDown:  return RETRO_DEVICE_ID_JOYPAD_DOWN;
		case GenericInputBinding::DPadLeft:  return RETRO_DEVICE_ID_JOYPAD_LEFT;
		case GenericInputBinding::DPadRight: return RETRO_DEVICE_ID_JOYPAD_RIGHT;
		case GenericInputBinding::Cross:     return RETRO_DEVICE_ID_JOYPAD_B;
		case GenericInputBinding::Circle:    return RETRO_DEVICE_ID_JOYPAD_A;
		case GenericInputBinding::Square:    return RETRO_DEVICE_ID_JOYPAD_Y;
		case GenericInputBinding::Triangle:  return RETRO_DEVICE_ID_JOYPAD_X;
		case GenericInputBinding::L1:        return RETRO_DEVICE_ID_JOYPAD_L;
		case GenericInputBinding::R1:        return RETRO_DEVICE_ID_JOYPAD_R;
		case GenericInputBinding::L2:        return RETRO_DEVICE_ID_JOYPAD_L2;
		case GenericInputBinding::R2:        return RETRO_DEVICE_ID_JOYPAD_R2;
		case GenericInputBinding::L3:        return RETRO_DEVICE_ID_JOYPAD_L3;
		case GenericInputBinding::R3:        return RETRO_DEVICE_ID_JOYPAD_R3;
		case GenericInputBinding::Start:     return RETRO_DEVICE_ID_JOYPAD_START;
		case GenericInputBinding::Select:    return RETRO_DEVICE_ID_JOYPAD_SELECT;
		default:                             return -1;
	}
}

static void UpdateArcadeInput()
{
	const JVS_MODE mode = ACJV::GetMode();
	// The keyboard as the first player's pad too, with the keys pcee2 gives the PS2
	// pad (arrows, J/K/L/I, Q/E, 1/3, 2/4, Backspace = Select, Return = Start):
	// not every frontend setup sends its keyboard as a RetroPad
	const auto key = [](unsigned id) {
		switch (id)
		{
			case RETRO_DEVICE_ID_JOYPAD_UP:     return RETROK_UP;
			case RETRO_DEVICE_ID_JOYPAD_DOWN:   return RETROK_DOWN;
			case RETRO_DEVICE_ID_JOYPAD_LEFT:   return RETROK_LEFT;
			case RETRO_DEVICE_ID_JOYPAD_RIGHT:  return RETROK_RIGHT;
			case RETRO_DEVICE_ID_JOYPAD_Y:      return RETROK_j;
			case RETRO_DEVICE_ID_JOYPAD_B:      return RETROK_k;
			case RETRO_DEVICE_ID_JOYPAD_A:      return RETROK_l;
			case RETRO_DEVICE_ID_JOYPAD_X:      return RETROK_i;
			case RETRO_DEVICE_ID_JOYPAD_L:      return RETROK_q;
			case RETRO_DEVICE_ID_JOYPAD_R:      return RETROK_e;
			case RETRO_DEVICE_ID_JOYPAD_L2:     return RETROK_1;
			case RETRO_DEVICE_ID_JOYPAD_R2:     return RETROK_3;
			case RETRO_DEVICE_ID_JOYPAD_L3:     return RETROK_2;
			case RETRO_DEVICE_ID_JOYPAD_R3:     return RETROK_4;
			case RETRO_DEVICE_ID_JOYPAD_SELECT: return RETROK_BACKSPACE;
			case RETRO_DEVICE_ID_JOYPAD_START:  return RETROK_RETURN;
			default:                            return RETROK_UNKNOWN;
		}
	};
	const auto pad = [&key](u32 port, unsigned id) {
		if (s_input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, id) != 0)
			return true;
		const unsigned k = key(id);
		return port == 0 && k != RETROK_UNKNOWN && s_input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, k) != 0;
	};
	const auto stick = [](u32 port, unsigned index, unsigned axis) {
		return static_cast<float>(s_input_state_cb(port, RETRO_DEVICE_ANALOG, index, axis)) / 32767.0f;
	};
	// a binding's state: its RetroPad button, or a stick past half way for the stick directions
	const auto held = [&](u32 port, GenericInputBinding g) {
		switch (g)
		{
			case GenericInputBinding::LeftStickUp:     return stick(port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y) < -0.5f;
			case GenericInputBinding::LeftStickDown:   return stick(port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y) > 0.5f;
			case GenericInputBinding::LeftStickLeft:   return stick(port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X) < -0.5f;
			case GenericInputBinding::LeftStickRight:  return stick(port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X) > 0.5f;
			case GenericInputBinding::RightStickUp:    return stick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y) < -0.5f;
			case GenericInputBinding::RightStickDown:  return stick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y) > 0.5f;
			case GenericInputBinding::RightStickLeft:  return stick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X) < -0.5f;
			case GenericInputBinding::RightStickRight: return stick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X) > 0.5f;
			default:
			{
				const int id = RetroIdForGeneric(g);
				return id >= 0 && pad(port, static_cast<unsigned>(id));
			}
		}
	};

	static bool s_coin_held[2], s_test_held;
	const bool lightgun = (mode == JVS_MODE::LIGHTGUN);
	const GunMapping& gm = ACJV::GetGunMapping();
	for (u32 p = 0; p < JVS_PLAYER_COUNT; p++)
	{
		u16 all = 0, pressed = 0;
		const auto add = [&](std::span<const InputBindingInfo> list, bool directions_and_start_only) {
			for (const InputBindingInfo& bi : list)
			{
				const std::string_view name(bi.name);
				if (name.ends_with("_Service"))
					continue; // L3 below, so Select stays the coin
				if (directions_and_start_only && !(name.ends_with("_Up") || name.ends_with("_Down") || name.ends_with("_Left") ||
													 name.ends_with("_Right") || name.ends_with("_Start")))
					continue;
				const u16 mask = static_cast<u16>(bi.bind_index);
				all |= mask;
				if (held(p, bi.generic_mapping))
					pressed |= mask;
			}
		};

		if (mode == JVS_MODE::TWINSTICK)
		{
			if (p == 0)
				add(ACJV::GetTwinstickBindings(), false);
		}
		else if (!lightgun)
		{
			add(p == 0 ? ACJV::GetButtonBindings() : ACJV::GetP2ButtonBindings(), true);
			std::span<const InputBindingInfo> layout = ACJV::GetFightingButtons();
			if (layout.empty())
				layout = ACJV::GetStandardButtons();
			if (layout.empty() && p == 0)
				layout = ACJV::GetRacingButtons();
			if (!layout.empty())
				add(layout, false);
			else if (mode != JVS_MODE::DRIVE && mode != JVS_MODE::DRUM)
				add(p == 0 ? ACJV::GetButtonBindings() : ACJV::GetP2ButtonBindings(), false); // the generic buttons 1-6
		}
		// the service switch: L3, or on a lightgun its third auxiliary button
		all |= JVS_BTN_SERVICE;
		if (pad(p, RETRO_DEVICE_ID_JOYPAD_L3) ||
			(lightgun && s_input_state_cb(p, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_AUX_C)))
			pressed |= JVS_BTN_SERVICE;
		if (!lightgun)
		{
			ACJV::SetButtonState(p, all & ~pressed, false);
			ACJV::SetButtonState(p, pressed, true);
		}
		else
		{
			// the gun games' buttons are set below; the service switch here, which the
			// gun calibration in the service menu needs (Time Crisis 3/4, Cobra: gig71, #69)
			ACJV::SetButtonState(p, JVS_BTN_SERVICE, (pressed & JVS_BTN_SERVICE) != 0);
		}

		// a coin per press of Select
		const bool coin = pad(p, RETRO_DEVICE_ID_JOYPAD_SELECT) ||
						  s_input_state_cb(p, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SELECT);
		if (coin && !s_coin_held[p])
			ACJV::InsertCoin(p);
		s_coin_held[p] = coin;
	}

	// the test switch (DIP 1): R3 on the first RetroPad toggles it
	const bool test = pad(0, RETRO_DEVICE_ID_JOYPAD_R3);
	if (test && !s_test_held)
		ACJV::ToggleDIPSwitchState(0);
	s_test_held = test;

	if (mode == JVS_MODE::DRIVE)
	{
		const float x = stick(0, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
		const float gas = static_cast<float>(s_input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, RETRO_DEVICE_ID_JOYPAD_R2)) / 32767.0f;
		const float brake = static_cast<float>(s_input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, RETRO_DEVICE_ID_JOYPAD_L2)) / 32767.0f;
		const bool left = pad(0, RETRO_DEVICE_ID_JOYPAD_LEFT), right = pad(0, RETRO_DEVICE_ID_JOYPAD_RIGHT);
		ACJV::SetWheelAxis(0, right ? 1.0f : std::max(x, 0.0f));
		ACJV::SetWheelAxis(1, left ? 1.0f : std::max(-x, 0.0f));
		// a digital R2/L2 reports no analog value: full travel then
		ACJV::SetWheelAxis(2, pad(0, RETRO_DEVICE_ID_JOYPAD_R2) ? std::max(gas, gas > 0.0f ? gas : 1.0f) : gas);
		ACJV::SetWheelAxis(3, pad(0, RETRO_DEVICE_ID_JOYPAD_L2) ? std::max(brake, brake > 0.0f ? brake : 1.0f) : brake);
	}
	else if (mode == JVS_MODE::DRUM)
	{
		// Taiko: Don = Left / B on the inner drum, Ka = L / R on the rim (the PS2 Tatacon wiring)
		static constexpr std::pair<unsigned, u32> drum[2][4] = {
			{{RETRO_DEVICE_ID_JOYPAD_LEFT, 0}, {RETRO_DEVICE_ID_JOYPAD_B, 3}, {RETRO_DEVICE_ID_JOYPAD_L, 5}, {RETRO_DEVICE_ID_JOYPAD_R, 4}},
			{{RETRO_DEVICE_ID_JOYPAD_LEFT, 2}, {RETRO_DEVICE_ID_JOYPAD_B, 7}, {RETRO_DEVICE_ID_JOYPAD_L, 1}, {RETRO_DEVICE_ID_JOYPAD_R, 6}},
		};
		for (u32 p = 0; p < 2; p++)
			for (const auto& [id, channel] : drum[p])
				ACJV::SetDrumHit(channel, pad(p, id));
	}
	else if (lightgun)
	{
		// the frontend's lightguns: aim across the picture, offscreen while Reload is held
		const u16 trig[2] = {gm.p1_trigger, gm.p2_trigger};
		const u16 start[2] = {gm.p1_start ? gm.p1_start : static_cast<u16>(JVS_BTN_START), gm.p2_start};
		u16 all = 0, pressed = 0;
		for (u32 p = 0; p < 2; p++)
		{
			const auto gun = [&](unsigned id) { return s_input_state_cb(p, RETRO_DEVICE_LIGHTGUN, 0, id); };
			const bool offscreen = gun(RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN) || gun(RETRO_DEVICE_ID_LIGHTGUN_RELOAD);
			const float x = (static_cast<float>(gun(RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X)) + 32767.0f) / 65534.0f;
			const float y = (static_cast<float>(gun(RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y)) + 32767.0f) / 65534.0f;
			ACJV::SetGunAimSource(p, true);
			ACJV::SetGunRelativeAim(p, offscreen ? -1.0f : x, offscreen ? -1.0f : y);

			// the crosshair: the Lightgun Crosshair option, drawn as the GunCon 2's is
			// (PCSX2's software cursor of a relative-aim pointer), since the arcade games
			// have none of their own and a mouse can't be calibrated without one (gig71, #69)
			if (s_arcade_crosshair < 0)
			{
				const char* colour = s_opt_lightgun_crosshair.c_str();
				const std::string image = LibretroCrosshairImage();
				s_arcade_crosshair = (std::strcmp(colour, "disabled") != 0 && !image.empty()) ? 1 : 0;
				for (u32 i = 0; i < 2 && s_arcade_crosshair; i++)
					ImGuiManager::SetSoftwareCursor(InputManager::MAX_POINTER_DEVICES + i, image,
						static_cast<float>(s_opt_upscale), static_cast<u32>(std::strtoul(colour, nullptr, 16)));
			}
			if (s_arcade_crosshair > 0)
			{
				const float w = ImGuiManager::GetWindowWidth(), h = ImGuiManager::GetWindowHeight();
				const float cx = offscreen ? -1.0f : x, cy = offscreen ? -1.0f : y;
				ImGuiManager::SetSoftwareCursorPosition(InputManager::MAX_POINTER_DEVICES + p,
					w > 0.0f ? cx * w : cx, h > 0.0f ? cy * h : cy);
			}

			// one trigger bit per gun; a 1-player cabinet's second gun shares the first's bits on player 2
			const u32 target = (p == 1 && !trig[1]) ? 1 : 0;
			const u16 t = (p == 0 || !trig[1]) ? trig[0] : trig[1];
			const u16 s = (p == 0 || !start[1]) ? start[0] : start[1];
			const bool fire = gun(RETRO_DEVICE_ID_LIGHTGUN_TRIGGER) || gun(RETRO_DEVICE_ID_LIGHTGUN_RELOAD);
			const bool st = gun(RETRO_DEVICE_ID_LIGHTGUN_START) || pad(p, RETRO_DEVICE_ID_JOYPAD_START);
			const bool pedal = gun(RETRO_DEVICE_ID_LIGHTGUN_AUX_A) || pad(p, RETRO_DEVICE_ID_JOYPAD_B);
			ACJV::SetButtonState(target, t, fire);
			// the D-pad (a pad's or the light gun's) as the I/O board's Up/Down/Left/Right,
			// which the service menu is moved through (gig71, #69)
			static constexpr struct { unsigned pad_id, gun_id; u16 bit; } dirs[] = {
				{RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP, JVS_BTN_UP},
				{RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN, JVS_BTN_DOWN},
				{RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT, JVS_BTN_LEFT},
				{RETRO_DEVICE_ID_JOYPAD_RIGHT, RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT, JVS_BTN_RIGHT}};
			// but not over a bit the game's gun uses: Time Crisis 4 and Cobra read the
			// trigger as Left and the gun sensor as Right, which the D-pad overwrote
			// every frame, so the trigger did nothing (gig71, #69)
			const u16 gun_bits = trig[0] | trig[1] | start[0] | start[1] | gm.pedal | gm.sensor | gm.link_2p;
			for (const auto& d : dirs)
				if (!(d.bit & gun_bits))
					ACJV::SetButtonState(p, d.bit, pad(p, d.pad_id) || gun(d.gun_id));
			ACJV::SetButtonState(target, s, st);
			// the I/O board's Push 1, the service menu's Enter (into Coin, Game Options...),
			// unless the game's gun uses that bit: A on a pad, Aux B on a light gun
			// (gig71, #69)
			if (!(JVS_BTN_1 & gun_bits))
				ACJV::SetButtonState(p, JVS_BTN_1, pad(p, RETRO_DEVICE_ID_JOYPAD_A) || gun(RETRO_DEVICE_ID_LIGHTGUN_AUX_B));
			if (gm.board == GunBoardModel::CameraVN)
				ACJV::SetGunForceOffscreen(pedal);
			else if (gm.pedal)
				ACJV::SetButtonState(p, gm.pedal, pedal);
			(void)all; (void)pressed;
		}
	}
}

static void UpdateInput()
{
	if (!s_input_poll_cb || !s_input_state_cb)
		return;

	// don't touch Pad state until the VM is fully up (first frame produced);
	// during VMManager::Initialize() the CPU thread is still constructing it
	if (s_frame_width == 0 && !s_hw_frame_seen)
		return;

	s_input_poll_cb();

	if (g_ArcadeMode)
	{
		UpdateArcadeInput();
		return;
	}

	static constexpr std::pair<unsigned, u32> button_map[] = {
		{RETRO_DEVICE_ID_JOYPAD_UP, PadDualshock2::Inputs::PAD_UP},
		{RETRO_DEVICE_ID_JOYPAD_RIGHT, PadDualshock2::Inputs::PAD_RIGHT},
		{RETRO_DEVICE_ID_JOYPAD_DOWN, PadDualshock2::Inputs::PAD_DOWN},
		{RETRO_DEVICE_ID_JOYPAD_LEFT, PadDualshock2::Inputs::PAD_LEFT},
		{RETRO_DEVICE_ID_JOYPAD_X, PadDualshock2::Inputs::PAD_TRIANGLE},
		{RETRO_DEVICE_ID_JOYPAD_A, PadDualshock2::Inputs::PAD_CIRCLE},
		{RETRO_DEVICE_ID_JOYPAD_B, PadDualshock2::Inputs::PAD_CROSS},
		{RETRO_DEVICE_ID_JOYPAD_Y, PadDualshock2::Inputs::PAD_SQUARE},
		{RETRO_DEVICE_ID_JOYPAD_SELECT, PadDualshock2::Inputs::PAD_SELECT},
		{RETRO_DEVICE_ID_JOYPAD_START, PadDualshock2::Inputs::PAD_START},
		{RETRO_DEVICE_ID_JOYPAD_L, PadDualshock2::Inputs::PAD_L1},
		{RETRO_DEVICE_ID_JOYPAD_L2, PadDualshock2::Inputs::PAD_L2},
		{RETRO_DEVICE_ID_JOYPAD_R, PadDualshock2::Inputs::PAD_R1},
		{RETRO_DEVICE_ID_JOYPAD_R2, PadDualshock2::Inputs::PAD_R2},
		{RETRO_DEVICE_ID_JOYPAD_L3, PadDualshock2::Inputs::PAD_L3},
		{RETRO_DEVICE_ID_JOYPAD_R3, PadDualshock2::Inputs::PAD_R3},
	};

	for (u32 port = 0; port < static_cast<u32>(s_pad_map.size()); port++)
	{
		const u32 pad = s_pad_map[port];

		// The buttons of the Analog Button Combo option (L3 + R3 unless set
		// otherwise) pressed together are the DualShock 2's Analog button,
		// which the RetroPad lacks: a game that leaves the pad in digital
		// mode until the player turns analog on (Ridge Racer V, #75) gets it
		// so, and none of the combo's buttons while it is held. Only the frame
		// they go down presses it: the pad forgets the button is held when
		// any other button is set after it, which here is every frame, so a
		// held one would toggle the mode again and again.
		static bool analog_held[8];
		static const unsigned combos[4][3] = {
			{},
			{RETRO_DEVICE_ID_JOYPAD_L3, RETRO_DEVICE_ID_JOYPAD_R3},
			{RETRO_DEVICE_ID_JOYPAD_L, RETRO_DEVICE_ID_JOYPAD_R, RETRO_DEVICE_ID_JOYPAD_SELECT},
			{RETRO_DEVICE_ID_JOYPAD_L, RETRO_DEVICE_ID_JOYPAD_R, RETRO_DEVICE_ID_JOYPAD_START},
		};
		const unsigned* combo = combos[s_analog_combo];
		const unsigned combo_len = s_analog_combo == 0 ? 0 : s_analog_combo == 1 ? 2 : 3;
		bool analog_button = combo_len != 0;
		for (unsigned i = 0; i < combo_len; i++)
			analog_button = analog_button && s_input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, combo[i]) != 0;
		const bool analog_press = analog_button && port < std::size(analog_held) && !analog_held[port];
		if (port < std::size(analog_held))
			analog_held[port] = analog_button;
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_ANALOG, analog_press ? 1.0f : 0.0f);

		for (const auto& [retro_id, ds2_bind] : button_map)
		{
			if (analog_button && std::find(combo, combo + combo_len, static_cast<unsigned>(retro_id)) != combo + combo_len)
			{
				Pad::SetControllerState(pad, ds2_bind, 0.0f);
				continue;
			}
			float value = s_input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, retro_id) ? 1.0f : 0.0f;
			// The DualShock 2's D-pad, face buttons and shoulder buttons are
			// pressure sensitive (Gran Turismo 4's throttle and brake, #74):
			// where the frontend reads how far a button is pressed (the
			// triggers of most pads), the game gets that; a button with no
			// analog value is fully pressed or not at all
			if (retro_id != RETRO_DEVICE_ID_JOYPAD_SELECT && retro_id != RETRO_DEVICE_ID_JOYPAD_START &&
				retro_id != RETRO_DEVICE_ID_JOYPAD_L3 && retro_id != RETRO_DEVICE_ID_JOYPAD_R3)
			{
				const int16_t pressure = s_input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, retro_id);
				if (pressure > 0)
					value = static_cast<float>(pressure) / 32767.0f;
			}
			Pad::SetControllerState(pad, ds2_bind, value);
		}

		// analog sticks: split each axis into the two directional binds
		static constexpr auto axis_value = [](int16_t v, bool negative) {
			const float f = static_cast<float>(v) / 32767.0f;
			return negative ? std::max(-f, 0.0f) : std::max(f, 0.0f);
		};

		const int16_t lx = s_input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
		const int16_t ly = s_input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
		const int16_t rx = s_input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X);
		const int16_t ry = s_input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y);

		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_L_LEFT, axis_value(lx, true));
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_L_RIGHT, axis_value(lx, false));
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_L_UP, axis_value(ly, true));
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_L_DOWN, axis_value(ly, false));
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_R_LEFT, axis_value(rx, true));
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_R_RIGHT, axis_value(rx, false));
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_R_UP, axis_value(ry, true));
		Pad::SetControllerState(pad, PadDualshock2::Inputs::PAD_R_DOWN, axis_value(ry, false));
	}

	// GunCon2 lightguns (bind indices from usb-lightgun/guncon2.cpp)
	for (u32 usb_port = 0; usb_port < 2; usb_port++)
	{
		if (!(s_lightgun_mask & (1u << usb_port)))
			continue;

		const auto gun = [&](unsigned id) {
			return s_input_state_cb(usb_port, RETRO_DEVICE_LIGHTGUN, 0, id);
		};

		// aim: [-0x8000,0x7fff] across the visible video -> relative half-axes
		const float x = std::clamp(static_cast<float>(gun(RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X)) / 32767.0f, -1.0f, 1.0f);
		const float y = std::clamp(static_cast<float>(gun(RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y)) / 32767.0f, -1.0f, 1.0f);
		USB::SetDeviceBindValue(usb_port, 18 /* BID_RELATIVE_LEFT  */, (x < 0.0f) ? -x : 0.0f);
		USB::SetDeviceBindValue(usb_port, 19 /* BID_RELATIVE_RIGHT */, (x > 0.0f) ? x : 0.0f);
		USB::SetDeviceBindValue(usb_port, 20 /* BID_RELATIVE_UP    */, (y < 0.0f) ? -y : 0.0f);
		USB::SetDeviceBindValue(usb_port, 21 /* BID_RELATIVE_DOWN  */, (y > 0.0f) ? y : 0.0f);

		static constexpr std::pair<unsigned, u32> gun_buttons[] = {
			{RETRO_DEVICE_ID_LIGHTGUN_TRIGGER, 13 /* BID_TRIGGER */},
			{RETRO_DEVICE_ID_LIGHTGUN_RELOAD, 16 /* BID_SHOOT_OFFSCREEN */},
			{RETRO_DEVICE_ID_LIGHTGUN_AUX_A, 3 /* BID_A */},
			{RETRO_DEVICE_ID_LIGHTGUN_AUX_B, 2 /* BID_B */},
			{RETRO_DEVICE_ID_LIGHTGUN_AUX_C, 1 /* BID_C */},
			{RETRO_DEVICE_ID_LIGHTGUN_START, 15 /* BID_START */},
			{RETRO_DEVICE_ID_LIGHTGUN_SELECT, 14 /* BID_SELECT */},
			{RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP, 4 /* BID_DPAD_UP */},
			{RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN, 6 /* BID_DPAD_DOWN */},
			{RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT, 7 /* BID_DPAD_LEFT */},
			{RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT, 5 /* BID_DPAD_RIGHT */},
		};
		for (const auto& [retro_id, bid] : gun_buttons)
			USB::SetDeviceBindValue(usb_port, bid, gun(retro_id) ? 1.0f : 0.0f);

		// The calibration shot, which the calibration screen of the Time
		// Crisis games needs and no other button gives (cubatilles, #47). A
		// frontend lightgun has no button left for it, so it is the
		// RetroPad's R3 on the gun's port, or trigger and reload held
		// together - an offscreen shot with the trigger down is nothing else.
		const bool calibrate = s_input_state_cb(usb_port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3) ||
							   (gun(RETRO_DEVICE_ID_LIGHTGUN_TRIGGER) && gun(RETRO_DEVICE_ID_LIGHTGUN_RELOAD));
		USB::SetDeviceBindValue(usb_port, 17 /* BID_RECALIBRATE */, calibrate ? 1.0f : 0.0f);
	}

	// USB mice (bind indices from usb-hid/usb-hid.cpp: the buttons are
	// INPUT_BUTTON_*, the pointer's axes INPUT_BUTTON__MAX + InputPointerAxis).
	// Each value sent is queued as a report, so only what changed is sent.
	for (u32 usb_port = 0; usb_port < 2; usb_port++)
	{
		if (!(s_mouse_mask & (1u << usb_port)))
			continue;

		const auto mouse = [&](unsigned id) {
			return s_input_state_cb(usb_port, RETRO_DEVICE_MOUSE, 0, id);
		};

		const int16_t dx = mouse(RETRO_DEVICE_ID_MOUSE_X);
		const int16_t dy = mouse(RETRO_DEVICE_ID_MOUSE_Y);
		if (dx != 0)
			USB::SetDeviceBindValue(usb_port, 7 /* INPUT_BUTTON__MAX + X */, static_cast<float>(dx));
		if (dy != 0)
			USB::SetDeviceBindValue(usb_port, 8 /* INPUT_BUTTON__MAX + Y */, static_cast<float>(dy));
		if (mouse(RETRO_DEVICE_ID_MOUSE_WHEELUP))
			USB::SetDeviceBindValue(usb_port, 10 /* INPUT_BUTTON__MAX + WheelY */, 1.0f);
		if (mouse(RETRO_DEVICE_ID_MOUSE_WHEELDOWN))
			USB::SetDeviceBindValue(usb_port, 10 /* INPUT_BUTTON__MAX + WheelY */, -1.0f);

		static constexpr std::pair<unsigned, u32> mouse_buttons[] = {
			{RETRO_DEVICE_ID_MOUSE_LEFT, 0 /* INPUT_BUTTON_LEFT */},
			{RETRO_DEVICE_ID_MOUSE_MIDDLE, 1 /* INPUT_BUTTON_MIDDLE */},
			{RETRO_DEVICE_ID_MOUSE_RIGHT, 2 /* INPUT_BUTTON_RIGHT */},
		};
		for (const auto& [retro_id, bind] : mouse_buttons)
		{
			const u32 bit = 1u << bind;
			const u32 down = mouse(retro_id) ? bit : 0;
			if ((s_mouse_buttons[usb_port] & bit) != down)
			{
				s_mouse_buttons[usb_port] ^= bit;
				USB::SetDeviceBindValue(usb_port, bind, down ? 1.0f : 0.0f);
			}
		}
	}
}

// pad_when_empty keeps the frontend's pipeline fed while nothing is being
// produced yet; the pacing loop in retro_run() drains without it, since a
// silent block there would be inserted into a stream that is running fine.
static void RETRO_CALLCONV AudioBufferStatus(bool active, unsigned occupancy, bool underrun_likely)
{
	s_audio_status_known.store(active, std::memory_order_release);
	s_audio_occupancy.store(occupancy, std::memory_order_release);
}

// When the next emulated frame is due by the wall clock, and what the pacing
// did since its last line in the log.
static std::chrono::steady_clock::time_point s_pace_due;
static struct
{
	u32 calls, frames, held, not_held, audio_refused;
	unsigned occupancy_min = 100, occupancy_max;
} s_pace_stats;

static std::chrono::steady_clock::duration PaceFramePeriod()
{
	const u32 fps_bits = s_vm_fps_bits.load(std::memory_order_acquire);
	const double fps = fps_bits ? std::bit_cast<float>(fps_bits) : 59.94f;
	return std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / fps));
}

// One emulated frame further.
static void PaceFrameRun()
{
	s_pace_due += PaceFramePeriod();
	s_pace_stats.frames++;
}

// Whether, with the frontend pacing, this retro_run() should repeat the last
// image instead of emulating a frame (see retro_run): the frontend's audio
// buffer is nearly full, and by the wall clock the VM is ahead as well.
//
// The buffer alone is not enough. Its fill arrives as a percentage, and how
// much audio 90% is depends on the driver's buffer: where that is small
// against a frame's worth, 90% is reached with the VM merely on time, and
// frames held on that made every game slow, with the sound breaking up
// (cubatilles, #48).
static bool FrontendAheadOfAudio()
{
	const auto now = std::chrono::steady_clock::now();
	const auto period = PaceFramePeriod();
	// Out of step after a pause, a stall or fast-forwarding: start over
	if (s_pace_due < now - std::chrono::milliseconds(100) || s_pace_due > now + std::chrono::milliseconds(250))
		s_pace_due = now;

	const unsigned occupancy = s_audio_occupancy.load(std::memory_order_acquire);
	const bool known = s_audio_status_known.load(std::memory_order_acquire);
	bool held = false;
	if (!s_internal_limiter.load(std::memory_order_acquire) && known && occupancy >= 90)
	{
		bool fast_forward = false;
		if (s_environ_cb && s_environ_cb(RETRO_ENVIRONMENT_GET_FASTFORWARDING, &fast_forward) && fast_forward)
			s_pace_due = now;
		else if (s_pace_due > now + period)
			held = true;
		else
			s_pace_stats.not_held++;
	}

	s_pace_stats.calls++;
	s_pace_stats.held += held;
	if (known)
	{
		s_pace_stats.occupancy_min = std::min(s_pace_stats.occupancy_min, occupancy);
		s_pace_stats.occupancy_max = std::max(s_pace_stats.occupancy_max, occupancy);
	}
	if (s_pace_stats.calls >= 600)
	{
#ifdef __SWITCH2__
		{
			// How fast it really runs, and what making compiled code executable costs.
			static auto s_last = std::chrono::steady_clock::now();
			const auto now = std::chrono::steady_clock::now();
			const double secs = std::chrono::duration<double>(now - s_last).count();
			s_last = now;
			u64 calls, bytes, micros;
			NXJit::TakeStats(&calls, &bytes, &micros);
			Console.WriteLnFmt("[Switch 2] {:.1f} s: {:.1f} frames/s emulated, code published {} times ({} KB) in {} ms",
				secs, secs > 0 ? s_pace_stats.frames / secs : 0.0, calls, bytes / 1024, micros / 1000);
		}
#endif
		// A line only when the pacing had something to do in that time
		if (s_pace_stats.held || s_pace_stats.not_held || s_pace_stats.audio_refused)
			Console.WriteLnFmt("Pacing, last {} calls: {} frames emulated, {} held, {} not held with a full buffer, audio kept back {} times, "
							   "audio buffer {}% to {}%{}",
				s_pace_stats.calls, s_pace_stats.frames, s_pace_stats.held, s_pace_stats.not_held, s_pace_stats.audio_refused,
				s_pace_stats.occupancy_min, s_pace_stats.occupancy_max, known ? "" : " (not reported)");
		s_pace_stats = {};
	}
	return held;
}

// Called once per emulated frame (and once per retro_run() that only repeats
// the image). Hands over one frame's worth of audio, never whatever is queued:
// SPU2's output does not line up with frames, and handing the frontend the
// backlog in bursts swung its buffer between empty and full, which with a
// synchronous driver is the pacing itself going uneven - the stutter on macOS's
// CoreAudio in #46. What is not handed over stays in the stream for the next
// frame.
static void OutputAudio(bool pad_when_empty = true)
{
	const u32 fps_bits = s_vm_fps_bits.load(std::memory_order_acquire);
	const double fps = fps_bits ? std::bit_cast<float>(fps_bits) : 59.94f;
	const double quantum = s_audio_sample_rate.load(std::memory_order_acquire) / fps;
	// A frame that came up short is made up on the next one, but no more than
	// that: the owed audio never grows past two frames' worth.
	s_audio_owed = std::min(s_audio_owed, quantum) + quantum;

	// Leave the frontend alone while its buffer is full: a synchronous driver
	// waits on a write into it until it drains, which is what paces the core,
	// but RetroArch's CoreAudio3 waits without a timeout, and with a device
	// that stopped draining it never returned (#36). Only at a full buffer:
	// holding back already at 90% took that wait away from where a synchronous
	// driver always sits, and the pacing with it (#46).
	if (s_audio_status_known.load(std::memory_order_acquire) &&
		s_audio_occupancy.load(std::memory_order_acquire) >= 100)
	{
		s_pace_stats.audio_refused++;
		s_audio_owed = std::min(s_audio_owed, quantum);
		return;
	}

	if (!s_audio_batch_cb)
		return;

	static float float_buffer[MAX_AUDIO_FRAMES_PER_RUN * 2];
	static int16_t s16_buffer[MAX_AUDIO_FRAMES_PER_RUN * 2];

	const u32 wanted = std::min<u32>(static_cast<u32>(s_audio_owed), MAX_AUDIO_FRAMES_PER_RUN);
	u32 frames = 0;
	{
		std::unique_lock lock(s_audio_stream_mutex);
		if (s_audio_stream)
			frames = s_audio_stream->PullFrames(float_buffer, wanted);
	}
	s_audio_owed -= frames;

	if (frames == 0)
	{
		// Keep the frontend's audio pipeline fed during boot, before the game has
		// produced any sound - and only then. Once it has, a call that finds nothing
		// buffered is just one where the samples land on the next call (SPU2 output
		// doesn't line up with frames exactly); padding there inserted a frame of
		// silence into a stream that was running fine - in Ace Combat 04, ~37% on
		// top of the real 48kHz, heard as stutter, and the surplus pinned the
		// frontend's buffer full so frames got held and audio withheld as well.
		if (!pad_when_empty || s_audio_frames_output.load(std::memory_order_relaxed) > 0)
			return;

		std::memset(s16_buffer, 0, (SAMPLE_RATE / 60) * 2 * sizeof(int16_t));
		s_audio_batch_cb(s16_buffer, SAMPLE_RATE / 60);
		return;
	}

	for (u32 i = 0; i < frames * 2; i++)
	{
		const float v = std::clamp(float_buffer[i], -1.0f, 1.0f);
		s16_buffer[i] = static_cast<int16_t>(v * 32767.0f);
	}
	s_audio_batch_cb(s16_buffer, frames);
	s_audio_frames_output.fetch_add(frames, std::memory_order_relaxed);
}

// Re-announce av_info whenever the VM's timing or our output size changes
// (PAL 50Hz detection after boot, PSX-mode 44.1kHz, upscale option, ...).
static void UpdateAVInfoIfChanged()
{
	// Initialized to what retro_get_system_av_info reported at startup, so the
	// first VM report only announces when it genuinely differs.
	static u32 last_fps_bits = 0; // 0 = "still the 59.94f startup default"
	static u32 last_sample_rate = SAMPLE_RATE;
	static u32 last_width = 0;
	static u32 last_height = 0;
	static u32 last_aspect_bits = 0;

	const u32 fps_bits = s_vm_fps_bits.load(std::memory_order_acquire);
	const u32 sample_rate = s_audio_sample_rate.load(std::memory_order_acquire);
	const u32 width = s_out_width.load(std::memory_order_acquire);
	const u32 height = s_out_height.load(std::memory_order_acquire);
	const u32 aspect_bits = s_aspect_bits.load(std::memory_order_acquire);

	// SET_SYSTEM_AV_INFO makes the frontend reinit the whole video driver
	// (context_destroy + re-negotiation on the HW-render path) — only worth it
	// for a real timing change. In HW-render mode geometry/aspect are handled
	// per-frame via SET_GEOMETRY (no reinit), so ignore them here. The fps
	// compare needs a tolerance: NTSC reports 59.94005994Hz vs the 59.94f
	// startup default, and that 0.00006Hz delta must not trigger a reinit.
	const float fps = fps_bits ? std::bit_cast<float>(fps_bits) : 0.0f;
	const float last_fps = last_fps_bits ? std::bit_cast<float>(last_fps_bits) : 59.94f;
	const bool timing_changed = std::abs(fps - last_fps) > 0.25f || sample_rate != last_sample_rate;
	const bool geometry_changed = width != last_width || height != last_height || aspect_bits != last_aspect_bits;
	if (!timing_changed && (HWRenderActive() || !geometry_changed))
		return;

	// don't announce anything until the VM has reported a real frame rate
	if (fps_bits == 0)
		return;

	last_fps_bits = fps_bits;
	last_sample_rate = sample_rate;
	last_width = width;
	last_height = height;
	last_aspect_bits = aspect_bits;

	// The frontend's video reinit runs inside this environment call while the
	// GS thread may still be chewing queued work that submits to the shared
	// queue — drain it first so the reinit doesn't race those submits. (The CPU
	// thread is parked here: retro_run hasn't posted its run token.)
	if (HWRenderActive() && MTGS::IsOpen())
	{
		std::atomic_bool gs_drained{false};
		MTGS::RunOnGSThread([&gs_drained]() { gs_drained.store(true, std::memory_order_release); });
		for (int i = 0; i < 1000 && !gs_drained.load(std::memory_order_acquire); i++)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}

	retro_system_av_info av_info;
	retro_get_system_av_info(&av_info);
	s_environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &av_info);
	INFO_LOG("libretro av_info: {}x{} @ {:.2f}Hz, {}Hz audio", av_info.geometry.base_width,
		av_info.geometry.base_height, av_info.timing.fps, sample_rate);
}

// Whether a frame the frontend has not seen yet is waiting to be presented.
// Call with s_frame_mutex held (the readback path publishes under it).
static bool PresentFramePending()
{
#ifdef ENABLE_VULKAN
	if (s_hw_render == HWRender::Vulkan)
	{
#ifdef HAVE_PARALLEL_GS
		if (s_parallel_gs)
			return ParallelGSRenderer::HasFrame();
#endif
		return VKLibretro::HasFrame();
	}
#endif
#ifdef ENABLE_OPENGL
	if (s_hw_render == HWRender::OpenGL)
		return GLLibretro::HasFrame();
#endif
	return s_frame_serial != s_frame_serial_seen;
}

// What the frontend is told about the picture, as opposed to what it is handed.
//
// The canvas handed over is the merged frame at the size the GS drew it, so it
// moves with the internal-resolution setting and with every field/frame merge -
// 640x448 one frame and 640x224 the next is ordinary for an interlaced game.
// Geometry is not the place for that. A frontend recomputes its viewport from
// the geometry, and one that is scaling by integers has to pick a different
// multiple every time the base moves, which is a picture that grows and shrinks
// by a whole step several times a second (issue #33).
//
// So the geometry carries the native resolution, which is stable across both,
// and the per-frame canvas size goes where it belongs: in the video callback,
// which is what tells the frontend how much of the render target to sample.
static void SyncHWRenderGeometry(u32 canvas_width, u32 canvas_height)
{
	const u64 native = GSLibretro::NativeSize.load(std::memory_order_acquire);
	const u32 width = native ? static_cast<u32>(native >> 32) : canvas_width;
	const u32 height = native ? static_cast<u32>(native & 0xffffffffu) : canvas_height;

	// The GS's aspect, not this file's reading of the option, so the two cannot
	// disagree about 480p or a widescreen patch.
	const float gs_aspect = GSLibretro::DisplayAspect.load(std::memory_order_acquire);
	const u32 aspect_bits = s_aspect_bits.load(std::memory_order_acquire);
	const float aspect = gs_aspect > 0.0f ?
		gs_aspect :
		(aspect_bits ? std::bit_cast<float>(aspect_bits) : (4.0f / 3.0f));

	if (width == s_hw_geom_width && height == s_hw_geom_height && aspect == s_hw_geom_aspect)
		return;

	s_hw_geom_width = width;
	s_hw_geom_height = height;
	s_hw_geom_aspect = aspect;

	retro_game_geometry geometry = {};
	geometry.base_width = width;
	geometry.base_height = height;
	geometry.max_width = GSLibretro::kMaxCanvasWidth;
	geometry.max_height = GSLibretro::kMaxCanvasHeight;
	geometry.aspect_ratio = aspect;
	s_environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
}

// The readback path hands each frame over at the size the GS drew it, so
// the geometry follows it, with the GS's aspect, as on the HW-render paths
static void SyncReadbackGeometry(u32 width, u32 height)
{
	static u32 s_width, s_height;
	static float s_aspect;
	const float gs_aspect = GSLibretro::DisplayAspect.load(std::memory_order_acquire);
	const float aspect = gs_aspect > 0.0f ? gs_aspect : 4.0f / 3.0f;
	if (width == s_width && height == s_height && aspect == s_aspect)
		return;
	s_width = width;
	s_height = height;
	s_aspect = aspect;

	retro_game_geometry geometry = {};
	geometry.base_width = width;
	geometry.base_height = height;
	geometry.max_width = MAX_WIDTH;
	geometry.max_height = MAX_HEIGHT;
	geometry.aspect_ratio = aspect;
	s_environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
}

void retro_run(void)
{
	// apply core option changes on the fly
	bool options_updated = false;
	if (s_environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &options_updated) && options_updated &&
		s_running.load(std::memory_order_acquire))
	{
		ReadCoreOptions(false);
		Host::RunOnCPUThread([]() {
			VMManager::SetLimiterMode(s_internal_limiter.load(std::memory_order_acquire) ?
				LimiterModeType::Nominal : LimiterModeType::Unlimited);
			VMManager::ApplySettings();
		});
	}

	UpdateAVInfoIfChanged();

	// announce the memory map once the VM has its memory allocated, so the
	// frontend's achievements/cheats can read EE RAM
	if (!s_memory_map_sent && eeMem && s_running.load(std::memory_order_acquire))
	{
		static retro_memory_descriptor descs[2];
		descs[0] = {RETRO_MEMDESC_SYSTEM_RAM, eeMem->Main, 0, 0x00000000u, 0, 0, Ps2MemSize::MainRam, "EE RAM"};
		descs[1] = {RETRO_MEMDESC_SYSTEM_RAM, eeMem->Scratch, 0, 0x70000000u, 0, 0, sizeof(eeMem->Scratch), "Scratchpad"};
		retro_memory_map mmap = {descs, 2};
		s_memory_map_sent = s_environ_cb(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &mmap);
	}

	if (s_running.load(std::memory_order_acquire))
		UpdateInput();

	// forward DS2 vibration to the frontend
	if (s_rumble_interface.set_rumble_state)
	{
		for (u32 port = 0; port < static_cast<u32>(s_pad_map.size()); port++)
		{
			const u32 packed = s_rumble_enabled ? s_pad_rumble[s_pad_map[port]].load(std::memory_order_relaxed) : 0;
			s_rumble_interface.set_rumble_state(port, RETRO_RUMBLE_STRONG, static_cast<u16>(packed >> 16));
			s_rumble_interface.set_rumble_state(port, RETRO_RUMBLE_WEAK, static_cast<u16>(packed & 0xFFFF));
		}
	}

	if (!s_running.load(std::memory_order_acquire))
	{
		// Boot completes asynchronously, after retro_load_game has returned
		// success. Notify the frontend on its own thread, outside the lock.
		std::string error;
		{
			std::unique_lock lock(s_frame_mutex);
			error.swap(s_boot_error);
		}
		if (!error.empty())
		{
			retro_message_ext message = {error.c_str(), 5000, 3, RETRO_LOG_ERROR,
				RETRO_MESSAGE_TARGET_ALL, RETRO_MESSAGE_TYPE_NOTIFICATION, -1};
			if (!s_environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &message))
			{
				retro_message legacy = {error.c_str(), 300};
				s_environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &legacy);
			}
			s_environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
			return;
		}

		// No game is running during normal shutdown.
		static std::vector<u32> black(DEFAULT_WIDTH * DEFAULT_HEIGHT, 0);
		if (s_video_cb)
			s_video_cb(black.data(), DEFAULT_WIDTH, DEFAULT_HEIGHT, DEFAULT_WIDTH * sizeof(u32));
		return;
	}

	// Debug aid (Debug > GS Dump Trigger File, off by default, so players are not
	// charged a file lookup a second): a libretro core has no hotkey for PCSX2's GS dump, so a file named
	// gsdump.trigger in <system>/pcsx2 records one instead. It holds the number of frames
	// (default 2) and is removed when the dump starts; the dump and a PNG of the frame go
	// next to it as gsdump_<serial>_<time>. Replaying the .gs file as content gives every
	// renderer the exact same frames, which is what renderer bugs need to be compared.
	if (s_gsdump_trigger)
	{
		static u32 s_trigger_poll = 0;
		if (++s_trigger_poll >= 60)
		{
			s_trigger_poll = 0;
			const std::string trigger = Path::Combine(s_system_dir, "gsdump.trigger");
			if (FileSystem::FileExists(trigger.c_str()))
			{
				u32 frames = 2;
				if (const std::optional<std::string> text = FileSystem::ReadFileToString(trigger.c_str()))
					frames = static_cast<u32>(std::clamp(std::atoi(text->c_str()), 1, 60));
				FileSystem::DeleteFilePath(trigger.c_str());
				std::string png = Path::Combine(s_system_dir,
					fmt::format("gsdump_{}_{}.png", VMManager::GetDiscSerial(), static_cast<u64>(std::time(nullptr))));
				Console.WriteLnFmt("GS dump of {} frame(s) requested: {}", frames, png);
				MTGS::RunOnGSThread([png = std::move(png), frames]() { GSQueueSnapshot(png, frames); });
			}
		}
	}

#ifdef ENABLE_OPENGL
	// The frontend replaced its GL context (see OnGLContextReset): every object
	// the GS device holds belongs to a share group that no longer exists, so
	// rebuild it against the new one. Deliberately here rather than in
	// context_reset — by now the frontend is out of EGL, so the GS thread can
	// swap contexts without blocking against it — and before the run token
	// below, so the CPU thread is still parked and this is the only thing
	// writing to the GS ring.
	if (s_gl_needs_reopen.load(std::memory_order_acquire))
	{
		s_gl_needs_reopen.store(false, std::memory_order_release);
		if (MTGS::IsOpen())
		{
			// -1 still running, 0 the GS thread cannot take a new context, 1 done.
			std::atomic<int> result{-1};
			MTGS::RunOnGSThread([&result]() {
				// Normally already done from context_destroy — but RetroArch
				// never calls it for a GL core when it rebuilds its video
				// driver (the same going-behind-the-core's-back the Vulkan path
				// works around by re-fetching its interface every frame), so
				// this is usually the first the GS thread hears of it, with the
				// context already dead.
				auto* dev = (g_gs_device && g_gs_device->GetRenderAPI() == RenderAPI::OpenGL) ?
					static_cast<GSDeviceOGL*>(g_gs_device.get()) : nullptr;
				if (dev && !dev->AbandonContext(false))
				{
					result.store(0, std::memory_order_release);
					return;
				}

				GSreopen(true, false, GSConfig.Renderer, std::nullopt);
				result.store(1, std::memory_order_release);
			});

			for (int i = 0; i < 5000 && result.load(std::memory_order_acquire) < 0; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));

			if (result.load(std::memory_order_acquire) == 0)
			{
				// Not a failure we can retry: this GS thread can never be given
				// another context, and building one anyway parks it inside the
				// driver for good, which would also hang the frontend the next
				// time it unloads the content. Leave the picture where it is
				// and say what fixes it.
				Console.Error("GL: The frontend replaced its context without announcing it, and the "
							  "old one cannot be released. Reload the content to get the picture back.");
				Host::AddKeyedOSDMessage("GLContextLost",
					TRANSLATE_STR("GS", "The video output was reset. Reload the content to resume, or "
									   "switch to the Vulkan renderer."),
					Host::OSD_CRITICAL_ERROR_DURATION);
			}
			else if (result.load(std::memory_order_acquire) < 0)
			{
				Console.Error("GL: The GS device did not come back; the picture will stay black.");
			}
		}
	}
#endif

	// Hand the CPU thread a frame of execution and wait for the result.
	//
	// Explicit libretro frame duplication: each retro_run() steps at most one
	// emulated frame. When the GS skips a duplicate frame there is no new image
	// to consume, so retro_run() passes nullptr to s_video_cb() to signal a
	// duplicate frame to the frontend (for RetroArch's Skip Duplicate Frames).
	//
	// What holds the speed to 100% is the frontend blocking on the audio it is
	// handed, the same as it already is for this core - nothing here limits by
	// wall clock, and SettingsOverride() turns the VM's own limiter off.
	// That blocking is also why the frontend may not run a frame here at all.
	// OutputAudio() never writes into a full buffer, because on some drivers
	// the write then blocks for good - but that also takes away the block
	// that holds the speed. On a display faster than the game, RetroArch
	// calls retro_run() once per refresh, and every call ran a frame: three
	// times too fast at 180Hz, and a 30fps game kept rushing ahead between
	// its own frames (issue #44). So while the frontend's audio buffer is
	// nearly full and the VM is ahead of the wall clock as well, this
	// call only repeats the last image and the audio catches up; the speed is
	// then held by the audio playing, as the block would have held it. Not
	// while fast-forwarding, where a full buffer is the point.
	const bool audio_ahead = FrontendAheadOfAudio();

	std::unique_lock lock(s_frame_mutex);
	bool got_frame = false;
	// Vulkan (not paraLLEl-GS, which presents from here itself) parks the GS
	// thread on each frame it publishes until a run takes it.
#ifdef ENABLE_VULKAN
	const bool vk_parked = s_hw_render == HWRender::Vulkan && !s_parallel_gs;
#else
	constexpr bool vk_parked = false;
#endif
	// Frame Handover: Previous Frame. Each run waits for the frame of the
	// token before its own, finished while the frontend showed the last one,
	// and the CPU thread emulates this run's frame after the call returns. The
	// picture handed over is then ready at the same point of every call,
	// however long its emulation took - even pacing, at a frame more input
	// lag (Immersion95, #65). How the core worked before #62, now chosen.
	const bool previous_frame = s_previous_frame.load(std::memory_order_acquire);
	if (!audio_ahead)
	{
#ifdef ENABLE_VULKAN
		// A frame waiting before this run's token was drawn from earlier
		// input: presenting it now would put every frame after it one behind
		// as well (Immersion95, #64). Skipped instead; the run's own frame
		// follows.
		if (vk_parked && !previous_frame && VKLibretro::DropFrame())
		{
			// logged at 1, 2, 4, 8... so a steady stream of them shows
			static u64 s_stale_frames = 0;
			s_stale_frames++;
			if ((s_stale_frames & (s_stale_frames - 1)) == 0)
				Console.WriteLnFmt("Vulkan: a frame drawn before this run was skipped ({} so far)", s_stale_frames);
		}
#endif
		const u64 drops_before = s_duplicate_frames.load(std::memory_order_acquire);
		PaceFrameRun();
		const u64 seq = ++s_run_seq;
		s_run_token = true;
		s_frame_cv.notify_all();

		const u64 wanted = previous_frame ? seq - 1 : seq;
		got_frame = s_frame_cv.wait_for(lock, std::chrono::milliseconds(200),
			[wanted]() { return s_done_seq >= wanted || s_session_ended; });

		// The CPU thread signals at its vsync, right after queueing that
		// vsync for the GS thread, which then still has the frame to draw.
		// Presenting at once handed the frontend the frame published before
		// it, a frame behind the input it was run with: one frame more input
		// lag than standalone, where the GS thread presents the frame itself
		// (issue #53, as LRPS2's fix for its issue #45). So wait for the GS
		// thread to have taken every queued vsync, or to have published a
		// frame - a HW path parks it in PublishFrame until this run takes it.
		// Bounded, so a stuck GS thread cannot stall the frontend for good.
		// A frame read back (Software, and the renderers copied to the
		// frontend) is not parked: the GS thread reads it back inside the
		// vsync it belongs to and goes on, so the previous vsync's frame can
		// still be waiting when this run starts, and taking it for this
		// vsync's handed over the frame before (Immersion95, #62). Those wait
		// for every queued vsync, the read-back of the last included.
		// Vulkan waits for the frame itself: the GS thread takes the vsync off
		// its queue before it has drawn and published the frame, so an empty
		// queue came before the frame, the run took nothing, and the frame was
		// taken by the next run instead - a frame behind for good with Skip
		// Presenting Duplicate Frames off, where every vsync publishes one
		// (Immersion95, #64). A vsync with nothing to publish is one the GS
		// reports as a dropped duplicate.
		// Previous Frame takes whatever the GS has finished and does not wait:
		// its frame was drawn while the frontend showed the one before.
		const bool wait_for_gs = !previous_frame && got_frame && s_running.load(std::memory_order_acquire) &&
			MTGS::IsOpen();
		if (vk_parked && wait_for_gs)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
			while (!PresentFramePending() && s_duplicate_frames.load(std::memory_order_acquire) == drops_before &&
				   std::chrono::steady_clock::now() < deadline)
			{
				lock.unlock();
				std::this_thread::sleep_for(std::chrono::microseconds(100));
				lock.lock();
			}
		}
		else if (wait_for_gs)
		{
			const bool parked = s_hw_render != HWRender::None;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
			while (MTGS::GetCurrentVsyncQueueSize() > 0 && !(parked && PresentFramePending()) &&
				   std::chrono::steady_clock::now() < deadline)
			{
				lock.unlock();
				std::this_thread::sleep_for(std::chrono::microseconds(100));
				lock.lock();
			}
		}
	}

	// This frame's audio goes to the frontend before its picture. A frontend
	// syncing to audio blocks on the write until the audio before it has
	// played, and it shows the picture as soon as it gets it when it does not
	// wait for vsync (a VRR display). Handed over after the picture, as it
	// was, the block came at the end of each call and the picture at the
	// end of the frame's emulation after it, so every frame was shown as much
	// later as it took longer to emulate - uneven on screen once retro_run()
	// waits for the frame of its own run (Immersion95, #65). Before it, the
	// picture follows the block, which goes by the audio playing. The CPU
	// thread is parked again at this point (with Frame Handover: Previous Frame
	// it runs the next frame meanwhile; the stream is read under its lock).
	OutputAudio();

#ifdef ENABLE_VULKAN
	if (s_hw_render == HWRender::Vulkan)
	{
		// Zero-copy present: consume the frame the GS just published and hand
		// its VkImage to the frontend. The retro_vulkan_image storage must
		// outlive this call (the frontend replays it for cached/duped frames).
		VKLibretro::Frame frame;

		// Ask the frontend for the interface every frame rather than trusting
		// the pointer context_reset handed over. RetroArch rebuilds its video
		// driver behind the core's back - toggling fullscreen (its F binding)
		// does exactly that - and frees the retro_hw_render_interface_vulkan it
		// gave us without calling context_destroy or context_reset, so the
		// cached pointer becomes freed memory and calling set_image through it
		// jumps into whatever now lives there.
		retro_hw_render_interface* hw_iface = nullptr;
		if (!s_environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &hw_iface) || !hw_iface ||
			hw_iface->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN)
		{
			hw_iface = nullptr;
		}
		auto* vulkan = reinterpret_cast<retro_hw_render_interface_vulkan*>(hw_iface);

		// Keep the GS thread's copy in step: it takes the frontend's queue lock
		// through this same interface on every submit.
		if (vulkan != VKLibretro::GetHWRenderInterface())
		{
			VKLibretro::SetHWRenderInterface(vulkan);
#ifdef HAVE_PARALLEL_GS
			if (s_parallel_gs)
				ParallelGSRenderer::SetHWRenderInterface(vulkan);
#endif
		}

#ifdef HAVE_PARALLEL_GS
		unsigned pgs_width = 0, pgs_height = 0;
		// paraLLEl-GS hands its frame over itself (it holds the image), at
		// the slot the frontend says, from here rather than from the GS thread
		if (s_parallel_gs)
		{
			if (vulkan && vulkan->set_image && ParallelGSRenderer::PresentFrame(vulkan, &pgs_width, &pgs_height))
			{
				s_hw_frame_seen = true;
				s_hw_last_width = pgs_width;
				s_hw_last_height = pgs_height;
				SyncHWRenderGeometry(pgs_width, pgs_height);
				if (s_video_cb)
					s_video_cb(RETRO_HW_FRAME_BUFFER_VALID, pgs_width, pgs_height, 0);
			}
			else if (s_video_cb)
			{
				s_video_cb(nullptr, s_hw_last_width ? s_hw_last_width : DEFAULT_WIDTH,
					s_hw_last_height ? s_hw_last_height : DEFAULT_HEIGHT, 0);
			}
		}
		else
#endif
		if (vulkan && vulkan->set_image && VKLibretro::ConsumeFrame(&frame))
		{
			s_hw_frame_seen = true;
			s_hw_last_width = frame.width;
			s_hw_last_height = frame.height;
			SyncHWRenderGeometry(frame.width, frame.height);
			static retro_vulkan_image vkimage;
			vkimage = {};
			vkimage.image_view = frame.view;
			vkimage.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			vkimage.create_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, frame.image,
				VK_IMAGE_VIEW_TYPE_2D, frame.format,
				{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY},
				{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
			vulkan->set_image(vulkan->handle, &vkimage, 0, nullptr, vulkan->queue_index);
			if (s_video_cb)
				s_video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame.width, frame.height, 0);
		}
		else if (s_video_cb)
		{
			// Nothing new (still booting, or a duplicate frame) - dupe, at the
			// size the last real frame was handed over at. s_frame_width belongs
			// to the readback path and is never set here, so the old fallback
			// announced 640x480 in between upscaled frames, and a frontend that
			// scales by integers recomputed its viewport on every one of them:
			// a picture that grows and shrinks by a whole step several times a
			// second (issue #33).
			s_video_cb(nullptr, s_hw_last_width ? s_hw_last_width : DEFAULT_WIDTH,
				s_hw_last_height ? s_hw_last_height : DEFAULT_HEIGHT, 0);
		}
	}
#endif

#ifdef ENABLE_OPENGL
	if (s_hw_render == HWRender::OpenGL)
	{
		// The frontend's context is current on this thread and the GS thread's
		// context shares its objects, so the texture the GS just published can
		// be read straight into the frontend's framebuffer.
		GLLibretro::Frame frame;
		if (s_gl_hw_render.get_current_framebuffer && GLLibretro::ConsumeFrame(&frame))
		{
			s_hw_frame_seen = true;
			s_hw_last_width = frame.width;
			s_hw_last_height = frame.height;
			SyncHWRenderGeometry(frame.width, frame.height);

			// Sharing objects does not share ordering: the fence is what says
			// the GS thread's rendering has actually landed, rather than just
			// been queued. Waiting on the server side costs this thread
			// nothing — the blit below is what ends up waiting.
			if (frame.fence)
			{
				glWaitSync(frame.fence, 0, GL_TIMEOUT_IGNORED);
				glDeleteSync(frame.fence);
			}

			if (s_gl_present_fbo == 0)
				glGenFramebuffers(1, &s_gl_present_fbo);

			const GLuint target_fbo = static_cast<GLuint>(s_gl_hw_render.get_current_framebuffer());
			glBindFramebuffer(GL_READ_FRAMEBUFFER, s_gl_present_fbo);
			glFramebufferTexture2D(
				GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, frame.texture, 0);
			glReadBuffer(GL_COLOR_ATTACHMENT0);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target_fbo);

			// A blit is masked by both of these, and this context is shared
			// with the GS thread's — whatever either side last set is still
			// set, so say what this one needs rather than assuming.
			glDisable(GL_SCISSOR_TEST);
			glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
			glBlitFramebuffer(0, 0, frame.width, frame.height, 0, 0, frame.width, frame.height,
				GL_COLOR_BUFFER_BIT, GL_NEAREST);

			// hw_render.bottom_left_origin is set, so the frontend reads the
			// lower-left frame.width x frame.height of its framebuffer — which
			// is exactly where a GL blit to (0,0) lands.
			glBindFramebuffer(GL_READ_FRAMEBUFFER, target_fbo);
			if (s_video_cb)
				s_video_cb(RETRO_HW_FRAME_BUFFER_VALID, frame.width, frame.height, 0);
		}
		else if (s_video_cb)
		{
			// Nothing new (still booting, or a duplicate frame) - dupe, at the
			// size the last real frame was handed over at. s_frame_width belongs
			// to the readback path and is never set here, so the old fallback
			// announced 640x480 in between upscaled frames, and a frontend that
			// scales by integers recomputed its viewport on every one of them:
			// a picture that grows and shrinks by a whole step several times a
			// second (issue #33).
			s_video_cb(nullptr, s_hw_last_width ? s_hw_last_width : DEFAULT_WIDTH,
				s_hw_last_height ? s_hw_last_height : DEFAULT_HEIGHT, 0);
		}
	}
#endif
	// Readback path. Written as its own condition rather than an else on the blocks
	// above, which compile out one by one as the renderers are switched off.
	if (!HWRenderActive())
	{
		if (got_frame && s_frame_serial != s_frame_serial_seen && s_frame_width > 0 && s_frame_height > 0 && s_video_cb)
		{
			s_frame_serial_seen = s_frame_serial;
			SyncReadbackGeometry(s_frame_width, s_frame_height);
#if defined(__APPLE__) && !defined(PCSX2_DISABLE_METAL)
			if (MetalGL::Active)
			{
				if (s_metal_draw_failed || !MetalGL::Blit(static_cast<u32>(s_metal_gl.get_current_framebuffer())))
				{
					retro_message message = {"Could not present the Metal frame to OpenGL.", 300};
					Console.Error(message.msg);
					lock.unlock();
					s_environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
					s_environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
					return;
				}
				s_video_cb(RETRO_HW_FRAME_BUFFER_VALID, s_frame_width, s_frame_height, 0);
			}
			else
#endif
				s_video_cb(s_frame_pixels.data(), s_frame_width, s_frame_height, s_frame_width * sizeof(u32));
		}
		else if (s_video_cb)
		{
			// no new frame produced (still booting or duplicate frame); pass nullptr for explicit frame duplication
			s_video_cb(nullptr, s_frame_width ? s_frame_width : DEFAULT_WIDTH,
				s_frame_height ? s_frame_height : DEFAULT_HEIGHT,
				(s_frame_width ? s_frame_width : DEFAULT_WIDTH) * sizeof(u32));
		}
	}
}

// Fixed upper bound for uncompressed PS2 state data (EE 32MB + IOP 2MB + GS +
// SPU2 + VU + zip overhead). libretro requires a stable serialize size, while
// the real state size varies per frame, so we pad up to this and store the
// actual length in a small header.
static constexpr size_t SERIALIZE_BUFFER_SIZE = 96 * 1024 * 1024;
static constexpr u32 SERIALIZE_MAGIC = 0x50325253; // 'P2RS'

struct SerializeHeader
{
	u32 magic;
	u32 reserved;
	u64 zip_size;
};

size_t retro_serialize_size(void)
{
	return SERIALIZE_BUFFER_SIZE;
}

// How long states take, for runahead (which takes one every frame): one INFO line per 300
static void LogStateTime(const char* what, Common::Timer::Value start)
{
	static double s_total[2];
	static u32 s_count[2];
	const int i = what[0] == 'l';
	s_total[i] += Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - start);
	if (++s_count[i] == 300)
	{
		INFO_LOG("state {}: {:.2f} ms on average", what, s_total[i] / s_count[i]);
		s_total[i] = 0;
		s_count[i] = 0;
	}
}

bool retro_serialize(void* data, size_t size)
{
	if (!s_running.load(std::memory_order_acquire) || size < sizeof(SerializeHeader))
		return false;

	bool result = false;
	Host::RunOnCPUThread(
		[data, size, &result]() {
			if (VMManager::GetState() != VMState::Running && VMManager::GetState() != VMState::Paused)
				return;

			// a raw state (no zip, no CRC, one copy) straight into the frontend's buffer
			const Common::Timer::Value start = Common::Timer::GetCurrentValue();
			Error error;
			size_t written = 0;
			if (!SaveState_SaveRaw(static_cast<u8*>(data), size, &written, &error))
			{
				ERROR_LOG("retro_serialize: {}", error.GetDescription());
				return;
			}
			result = true;
			LogStateTime("save", start);
		},
		true);

	return result;
}

bool retro_unserialize(const void* data, size_t size)
{
	if (!s_running.load(std::memory_order_acquire) || size < sizeof(SerializeHeader))
		return false;

	const u8* bytes = static_cast<const u8*>(data);
	const bool raw = SaveState_IsRaw(bytes, size);
	// runahead in the same instance: the compiled code stays (PCEE2_KEEP_CODE=0 turns it off)
	int context = 0;
	const char* keep_env = std::getenv("PCEE2_KEEP_CODE");
	const bool keep_code = raw && !(keep_env && keep_env[0] == '0') &&
		LibretroHost::s_environ_cb && LibretroHost::s_environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context) &&
		context == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE;
	// states of earlier builds: a SerializeHeader and an uncompressed zip
	SerializeHeader header = {};
	if (!raw)
	{
		std::memcpy(&header, data, sizeof(header));
		if (header.magic != SERIALIZE_MAGIC || sizeof(SerializeHeader) + header.zip_size > size)
			return false;
	}

	bool result = false;
	Host::RunOnCPUThread(
		[bytes, size, raw, keep_code, &header, &result]() {
			if (VMManager::GetState() != VMState::Running && VMManager::GetState() != VMState::Paused)
				return;

			const Common::Timer::Value start = Common::Timer::GetCurrentValue();
			Error error;
			if (raw ? !SaveState_LoadRaw(bytes, size, &error, keep_code) :
					  !SaveState_UnzipFromBuffer(bytes + sizeof(SerializeHeader), header.zip_size, &error))
			{
				ERROR_LOG("retro_unserialize: {}", error.GetDescription());
				return;
			}

			result = true;
			LogStateTime("load", start);
		},
		true);

	return result;
}

void retro_cheat_reset(void) {}
void retro_cheat_set(unsigned index, bool enabled, const char* code) {}

unsigned retro_get_region(void)
{
	const u32 fps_bits = s_vm_fps_bits.load(std::memory_order_acquire);
	return (fps_bits && std::bit_cast<float>(fps_bits) < 55.0f) ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
}

void retro_set_controller_port_device(unsigned port, unsigned device) {}

// EE main memory, exposed so the frontend's achievements, cheats and memory
// inspection work. eeMem is allocated during CPU thread startup; until then
// (or after shutdown) report no memory.
void* retro_get_memory_data(unsigned id)
{
	if (id == RETRO_MEMORY_SYSTEM_RAM && eeMem && s_running.load(std::memory_order_acquire))
		return eeMem->Main;
	return nullptr;
}

size_t retro_get_memory_size(unsigned id)
{
	if (id == RETRO_MEMORY_SYSTEM_RAM)
		return Ps2MemSize::MainRam;
	return 0;
}

//////////////////////////////////////////////////////////////////////////
// Host implementation
//////////////////////////////////////////////////////////////////////////

void Host::CommitBaseSettingChanges()
{
	// in-memory settings; nothing to persist
}

void Host::LoadSettings(SettingsInterface& si, std::unique_lock<std::mutex>& lock)
{
}

void Host::CheckForSettingsChanges(const Pcsx2Config& old_config)
{
}

bool Host::RequestResetSettings(bool folders, bool core, bool controllers, bool hotkeys, bool ui)
{
	return false;
}

void Host::SetDefaultUISettings(SettingsInterface& si)
{
}

bool Host::LocaleCircleConfirm()
{
	return false;
}

std::unique_ptr<ProgressCallback> Host::CreateHostProgressCallback()
{
	return ProgressCallback::CreateNullProgressCallback();
}

void Host::ReportInfoAsync(const std::string_view title, const std::string_view message)
{
	if (!title.empty() && !message.empty())
		INFO_LOG("ReportInfoAsync: {}: {}", title, message);
	else if (!message.empty())
		INFO_LOG("ReportInfoAsync: {}", message);
}

void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
	if (!title.empty() && !message.empty())
		ERROR_LOG("ReportErrorAsync: {}: {}", title, message);
	else if (!message.empty())
		ERROR_LOG("ReportErrorAsync: {}", message);
}

void Host::OpenURL(const std::string_view url)
{
}

bool Host::CopyTextToClipboard(const std::string_view text)
{
	return false;
}

std::string Host::GetTextFromClipboard()
{
	// No host clipboard access from within the libretro core.
	return std::string();
}

void Host::BeginTextInput()
{
}

void Host::EndTextInput()
{
}

std::optional<WindowInfo> Host::GetTopLevelWindowInfo()
{
	WindowInfo wi;
	wi.type = WindowInfo::Type::Surfaceless;
	wi.surface_width = DEFAULT_WIDTH;
	wi.surface_height = DEFAULT_HEIGHT;
	wi.surface_scale = 1.0f;
	return wi;
}

void Host::OnInputDeviceConnected(const std::string_view identifier, const std::string_view device_name)
{
}

void Host::OnInputDeviceDisconnected(const InputBindingKey key, const std::string_view identifier)
{
}

void Host::SetMouseMode(bool relative_mode, bool hide_cursor)
{
}

void Host::SetMouseLock(bool state)
{
}

std::optional<WindowInfo> Host::AcquireRenderWindow(bool recreate_window)
{
	// v1: surfaceless; the SW renderer draws into memory and we read it back
	WindowInfo wi;
	wi.type = WindowInfo::Type::Surfaceless;
	wi.surface_width = DEFAULT_WIDTH;
	wi.surface_height = DEFAULT_HEIGHT;
	wi.surface_scale = 1.0f;
	return wi;
}

void Host::ReleaseRenderWindow()
{
}

void Host::BeginPresentFrame()
{
}

void Host::RequestResizeHostDisplay(s32 width, s32 height)
{
}

void Host::OnVMStarting()
{
}

void Host::OnVMStarted()
{
}

void Host::OnVMDestroyed()
{
}

void Host::OnVMPaused()
{
}

void Host::OnVMResumed()
{
}

void Host::OnGameChanged(const std::string& title, const std::string& elf_override, const std::string& disc_path,
	const std::string& disc_serial, u32 disc_crc, u32 current_crc)
{
	INFO_LOG("Game changed: {} ({})", title, disc_serial);
}

void Host::OnGameListFavoriteChanged(const std::string& path)
{
	// The frontend keeps its own playlists; there is no game list to update.
}

void Host::OnPerformanceMetricsUpdated()
{
}

void Host::OnSaveStateLoading(const std::string_view filename)
{
}

void Host::OnSaveStateLoaded(const std::string_view filename, bool was_successful)
{
}

void Host::OnSaveStateSaved(const std::string_view filename)
{
}

void Host::RunOnCPUThread(std::function<void()> function, bool block /* = false */)
{
	if (s_is_cpu_thread)
	{
		function();
		return;
	}

	bool done = false;
	std::unique_lock lock(s_cpu_work_mutex);
	// Check under the same lock as cancellation so a failed session
	// cannot leave a late request waiting on an empty CPU thread.
	if (!s_running.load(std::memory_order_acquire))
		return;

	s_cpu_work.push_back({std::move(function), block ? &done : nullptr});
	s_cpu_work_pending.store(true, std::memory_order_release);
	s_frame_cv.notify_all();
	if (block)
		s_cpu_work_completed.wait(lock, [&done]() { return done; });
}

void Host::RunOnGSThread(std::function<void()> function)
{
	MTGS::RunOnGSThread(std::move(function));
}

void Host::RefreshGameListAsync(bool invalidate_cache)
{
}

void Host::CancelGameListRefresh()
{
}

bool Host::IsFullscreen()
{
	return false;
}

void Host::SetFullscreen(bool enabled)
{
}

void Host::OnCaptureStarted(const std::string& filename)
{
}

void Host::OnCaptureStopped()
{
}

void Host::RequestExitApplication(bool allow_confirm)
{
	VMManager::SetState(VMState::Stopping);
}

void Host::RequestExitBigPicture()
{
}

void Host::RequestVMShutdown(bool allow_confirm, bool allow_save_state, bool default_save_state)
{
	VMManager::SetState(VMState::Stopping);
}

void Host::OnAchievementsLoginSuccess(const char* username, u32 points, u32 sc_points, u32 unread_messages)
{
}

void Host::OnAchievementsLoginRequested(Achievements::LoginRequestReason reason)
{
}

void Host::OnAchievementsHardcoreModeChanged(bool enabled)
{
}

void Host::OnAchievementsRefreshed()
{
}

void Host::OnCoverDownloaderOpenRequested()
{
}

void Host::OnCreateMemoryCardOpenRequested()
{
}

bool Host::InBatchMode()
{
	return true;
}

bool Host::InNoGUIMode()
{
	return true;
}

bool Host::ShouldPreferHostFileSelector()
{
	return false;
}

void Host::OpenHostFileSelectorAsync(std::string_view title, bool select_directory, FileSelectorCallback callback,
	FileSelectorFilters filters, std::string_view initial_directory)
{
	callback(std::string());
}

int Host::LocaleSensitiveCompare(std::string_view lhs, std::string_view rhs)
{
	const int res = std::strncmp(lhs.data(), rhs.data(), std::min(lhs.size(), rhs.size()));
	if (res != 0)
		return res;
	return lhs.size() > rhs.size() ? 1 : (lhs.size() < rhs.size() ? -1 : 0);
}

void Host::PumpMessagesOnCPUThread()
{
	// run deferred work first (settings changes, reset requests, ...)
	DrainCPUWork();

	if (!s_running.load(std::memory_order_acquire))
		return;

	// track the VM's vertical frequency for PAL/NTSC av_info reporting
	const float fps = VMManager::GetFrameRate();
	if (fps > 0.0f)
		s_vm_fps_bits.store(std::bit_cast<u32>(fps), std::memory_order_release);

	// frames arrive asynchronously via FramebufferReadbackCallback on the GS
	// thread; nothing to read back here
	static u32 s_frame_counter = 0;
	if ((s_frame_counter++ % 120) == 0)
	{
		u32 width, height;
		{
			std::unique_lock lock(s_frame_mutex);
			width = s_frame_width;
			height = s_frame_height;
		}
		INFO_LOG("libretro frame {}: {}x{} audio_frames={}", s_frame_counter - 1, width, height,
			s_audio_frames_output.load(std::memory_order_relaxed));
	}

	// pacing: signal frame done, then wait for the next run token, servicing
	// queued CPU work (savestates, resets, ...) while parked
	std::unique_lock lock(s_frame_mutex);
	s_done_seq = s_taken_seq;
	s_frame_cv.notify_all();
	for (;;)
	{
		s_frame_cv.wait(lock, []() {
			return s_run_token || s_cpu_work_pending.load(std::memory_order_acquire) ||
				   !s_running.load(std::memory_order_acquire);
		});

		if (s_cpu_work_pending.load(std::memory_order_acquire))
		{
			lock.unlock();
			DrainCPUWork();
			lock.lock();
			continue;
		}

		break;
	}
	s_run_token = false;
	s_taken_seq = s_run_seq;
}

s32 Host::Internal::GetTranslatedStringImpl(
	const std::string_view context, const std::string_view msg, char* tbuf, size_t tbuf_space)
{
	if (msg.size() > tbuf_space)
		return -1;
	else if (msg.empty())
		return 0;

	std::memcpy(tbuf, msg.data(), msg.size());
	return static_cast<s32>(msg.size());
}

std::string Host::TranslatePluralToString(const char* context, const char* msg, const char* disambiguation, int count)
{
	TinyString count_str = TinyString::from_format("{}", count);

	std::string ret(msg);
	for (;;)
	{
		std::string::size_type pos = ret.find("%n");
		if (pos == std::string::npos)
			break;

		ret.replace(pos, pos + 2, count_str.view());
	}

	return ret;
}

std::optional<u32> InputManager::ConvertHostKeyboardStringToCode(const std::string_view str)
{
	return std::nullopt;
}

std::optional<std::string> InputManager::ConvertHostKeyboardCodeToString(u32 code)
{
	return std::nullopt;
}

const char* InputManager::ConvertHostKeyboardCodeToIcon(u32 code)
{
	return nullptr;
}

BEGIN_HOTKEY_LIST(g_host_hotkeys)
END_HOTKEY_LIST()
