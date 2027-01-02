# Changelog of the libretro core

What changed in the libretro core of this fork, newest first. Changes that come with a merge of upstream PCSX2 are in upstream's own history; a merge is noted here with the upstream version it brought in.

## January 2027

- On Linux, the OpenGL renderer no longer crashes when it starts in a frontend that uses a GLX context, as RetroArch can on X11.

## December 2026

- On macOS, the core can allocate emulated RAM and mirrored graphics memory in a frontend running under App Sandbox.
- The experimental Metal renderer for OpenGL alternates between two shared textures. It presents the current frame on each call and checks that OpenGL has finished reading the other texture before Metal reuses it.

- macOS has an experimental Metal renderer option that shares an IOSurface with an OpenGL core frontend. It avoids per-frame CPU readback and keeps the existing Metal option available.
- Texture Replacements can now read packs from the system directory or from a textures folder next to the game. Default keeps the setting from PCSX2.ini. The new option does not move texture dumps.
- Windows OpenGL games now set up sharing on the frontend thread before starting the renderer. This avoids asking the driver to share directly from a context that another thread still has current while loading a save state.
- On Windows, the log now includes the frontend and pbuffer pixel formats and the error for each requested OpenGL version if the graphics thread cannot create a shared context.
- On Windows, the OpenGL renderer creates its shared context on the same device context as the frontend so drivers that reject sharing across drawables can start the game.
- If a game fails to start while the frontend is taking a save state, the snapshot request returns failure instead of leaving the frontend stuck on the loading screen.
- If the virtual machine fails to start after the frontend has accepted a game, the core now reports the startup error and asks the frontend to close the game instead of showing a black screen indefinitely.
- You can select 5× and 6× in Internal Resolution. Both GPU presentation and readback support the larger frames, including 512-line PAL output.

- At 4× internal resolution we now pass all 2048 lines of a 512-line PAL frame to the frontend on the readback path, including Metal. Previously we scaled the image down to 1920 lines.
- Texture replacement ZIPs keep one file-backed reader per active map. Consecutive texture loads from the same pack reuse its directory, including background loads. Switching archives closes the previous reader.

- New memory cards are created on a fresh setup: with no card in either folder, the memory card folder (`<saves>/pcsx2/memcards`) was never made, so PCSX2 could not create `Mcd001.ps2` in it and every game ran without a card (paperweightorder, #76). The core no longer asks RetroArch for Memory Card Folder before its options are registered, which RetroArch logged as "GET_VARIABLE: pcsx2_memcard_folder - Not implemented".
- The patches in your own `.pnach` files in `system/pcsx2/patches/` are applied, and with the Cheats option the cheats in `system/pcsx2/cheats/` (Watkinsjo2, #79). Named ones, such as Silent Hill 2's and 3's 60 FPS patches, were skipped: standalone PCSX2 turns each on in a game's properties, which the core has no place for, so only the widescreen and no-interlacing patches ever came on. Now every patch and cheat in those files is on. Of the built-in patches, which hold alternatives that exclude each other, only widescreen and no-interlacing are applied, by their options, as before.

- Namco System 246/256: a game's SRAM is kept in the memory card folder, as `<.acgame name>.sram.bin`, instead of beside the game's files (manliodp, #78). An SRAM already beside the game is copied there the first time, so its settings and scores carry over; the one beside the game is no longer written.
- Namco System 246/256: a game boots on the first start after installing the core, when the memory card folder (`<saves>/pcsx2/memcards`) does not exist yet. Only its last level was created, so with `pcsx2` missing too the dongle could not be copied there and the game stopped with "The dongle image is not in the memory card folder".
- The DualShock 2's pressure-sensitive buttons (D-pad, face buttons, L1, R1, L2, R2) take how far a button is pressed where RetroArch reads it, as it does for the analog triggers of most pads: Gran Turismo 4's throttle and brake on R2 and L2 are no longer only full or off (carothersmarx, #74). A button RetroArch has no analog value for stays fully pressed or released.
- L3 and R3 pressed together are the DualShock 2's Analog button, which the RetroPad does not have: games that start with the pad in digital mode and wait for the player to turn analog on, such as Ridge Racer V, can use the sticks (demifiend9, #75). While both are held, neither reaches the game as L3 or R3. Core option Analog Button Combo picks L1 + R1 + Select or L1 + R1 + Start instead, or disables it for games that use L3 + R3 themselves (God of War).
- Memory cards are kept with RetroArch's other save files, in `<saves>/pcsx2/memcards`, instead of `<system>/pcsx2/memcards` (paperweightorder, #76). Core option Memory Card Folder = System keeps them in `<system>/pcsx2/memcards` as before, for players who share that folder with other software (demifiend9). When the chosen folder has no card and the other one has, the cards are copied into it on loading content, never moved, so the other folder keeps its own; if one cannot be copied, the copies are removed again and the core uses the other folder.

## November 2026

- Fixed a division by zero in the audio output that could crash RetroArch. The core can rebuild its audio stream on the emulator's thread while a game runs (a Namco System 256 game's faster IOP clock takes the sample rate from 48000 to 64000 Hz); RetroArch's thread could still be reading the old stream, whose buffer was already gone, and divided by its size of 0. The stream now takes its place and leaves it under the lock the audio output reads it with (rockohoward, #73).
- Namco System 246/256 games in a folder reached through a symbolic link (for example `mklink /D` on Windows) boot again. The game's `host:` files are found in the folder the link points to, but the boot ELF was compared with its path through the link, didn't match, and loaded from an empty path: a black screen (#71).
- Namco System 246/256 light gun games: the I/O board's Push 1, which the service menu takes as Enter to open Coin Options, Game Options and the other submenus, is A on a pad or Aux B on the light gun (gig71, #69).
- Time Crisis 4 and Cobra The Arcade: the gun's trigger works again. Those games read it as the I/O board's Left and the gun sensor as Right, and the D-pad for the service menu (above) overwrote both every frame; the D-pad now leaves alone the bits a game's gun uses (gig71, #69).
- Namco System 246/256 light gun games: the Lightgun Crosshair option draws a crosshair where each gun aims, as for the GunCon 2 (the games have none, and with a mouse the gun could not be calibrated without one); the D-pad, a pad's or the light gun's, is the I/O board's Up/Down/Left/Right, which the service menu is moved through (gig71, #69).
- Namco System 246/256 light gun games (Time Crisis 3 and 4, Cobra The Arcade): the service switch (L3, or the light gun's Aux C) reaches the game, so its service menu and the gun calibration can be entered. It was set only for the other games (gig71, #69).
- Graphics > Skip Presenting Duplicate Frames: duplicate vsyncs are handed to RetroArch as frame dupes (`NULL`) instead of running an extra emulated frame inside `retro_run()`, with paraLLEl-GS and the Software/readback path included. Enable Settings > Video > Synchronization > Skip Duplicate Frames in RetroArch (nightly / 1.22.3+) to skip presenting them; on RetroArch 1.22.2 and older without that setting, a 30fps game goes back to 60 presents with every second one repeated.
- New option System > On-Screen Notifications: off hides the emulator's notifications over the picture (savestates, memory cards, warnings), as standalone PCSX2's message position None does; they still go to the log. On by default, as before (Immersion95, #68).
- One frame less input lag with Skip Presenting Duplicate Frames off and with paraLLEl-GS, as with it on and in standalone PCSX2; with the Vulkan renderer too, which waits for the frame of the vsync it ran (the GS thread takes the vsync off its queue before it has drawn the frame, so the run ended without it and the next run took it), and skips a frame drawn before the run if one is still waiting; with the Software renderer too (and the renderers copied to the frontend), whose frame read back for the vsync before could stand in for this vsync's: from the start of the game, each frame handed to RetroArch was the one run before the input, and the frame for that input was emulated only after RetroArch had it. A frame the emulator finished without being asked for one (the first after boot) counted as the next one asked for. (Immersion95, #62).
- New option System > Frame Handover: In Step (the default, as above) or Previous Frame, which hands over the frame finished before and emulates the next while RetroArch shows it - even frame pacing on a VRR display without vsync, at a frame more input lag; the VRR Frame Pacing option of the test builds is gone, it made pacing less even on every renderer (Immersion95, #65).
- Each frame's audio is handed to RetroArch before its picture, so on a VRR display without vsync a frame is shown when the audio before it has played, not as much later as it took longer to emulate (Immersion95, #65).

## October 2026

- A savestate loaded right at the start (RetroArch's Auto Load State) no longer comes up black with repeated TLB misses: when the state's memory mapping overlapped the BIOS's one it replaced, part of the restored mapping was removed again (村林千春).
- Linux arm64 and webOS: the core is built for ARMv8.0, so it starts on CPUs without the ARMv8.1 atomics (Cortex-A53, Cortex-A73, as in LG webOS TVs); it was built for ARMv8.1 and crashed right after the video driver started, with nothing in the log. Where the CPU has the atomics, they are still used, picked at run time (alex).
- Graphics > Dithering has Force 32-bit, as in standalone PCSX2: the hardware renderers keep 16-bit colors at full 32-bit precision, without dithering; it breaks rendering in some games (Immersion95, #63).
- Software renderer (and the others when copied to RetroArch): the frame goes to RetroArch at the size the GS drew it, unfiltered. It was stretched with bilinear filtering into a fixed 640x480 (times the upscale) picture, so it came out soft, and letterboxed in it to its aspect, so a 480p game had black bars (Immersion95, #60, #61).
- Progressive scan (480p) games are shown at 4:3, as with paraLLEl-GS, not stretched to 3:2: PCSX2's Auto 4:3/3:2 stayed in effect whatever the Aspect Ratio option said. The option's 4:3 and 16:9 now also apply with every renderer; before, only the aspect reported before the first frame followed them (Immersion95, #61).
- Merged up to upstream PCSX2 v2.9.138: texture-cache and hardware-renderer fixes, replacement textures from zip files, memory-card conversion fixes, VMA 3.4 and `vkCmdPipelineBarrier2` in the Vulkan renderer. The shader cache is rebuilt once.
- macOS: new Renderer choice Metal (Hardware, copied to frontend). PCSX2's own Metal renderer draws on a Metal device of its own and each frame is copied back to RetroArch, as the Software renderer's are, whatever video driver RetroArch runs; libretro has no Metal context to hand the frame over directly. Its shaders are built into the core. Like the other hardware renderers, switching to or from it takes effect at the next start of the content.
- GS dumps for renderer bugs: with the new option Debug > GS Dump Trigger File enabled, a file named `gsdump.trigger` in `system/pcsx2/` records one (it holds the number of frames, 2 if empty, and is removed when the dump starts), with a PNG of the frame beside it; RetroArch has no hotkey for PCSX2's GS dump. A `.gs` dump also loads as content and plays in PCSX2's dump replayer, so one dump gives every renderer the same frames to compare (a compressed `.gs.xz` or `.gs.zst` once unpacked).
- New option Graphics > Raster Order Views (Experimental), off by default as in standalone PCSX2: blending and depth effects read the render target in the shader instead of through a texture barrier, which on Apple GPUs splits the render pass every time.
- macOS: setting the environment variable `PCSX2_MVK_ASYNC_SUBMIT=1` before starting RetroArch makes MoltenVK translate each frame to Metal on its own thread with the Vulkan renderer, so the GS thread is not held up by it. For testing only: MoltenVK can free a frame still queued for presentation with it on, which crashes RetroArch at random.
- ARM64: faster EE and IOP recompilers. A conditional branch whose two destinations are known jumps straight to whichever block it takes instead of through the dispatcher; MFSA/MTSA, MTSAB/MTSAH, QFSRV, the PDIV* divides and PREF are compiled in the block rather than called out to the interpreter; and the IOP's idle loop is skipped to its next event, as the x86 recompiler does under the Wait Loop speedhack.
- The macOS arm64 core is built with link-time optimisation of the emulator core (`LTO_PCSX2_CORE`), which builds on arm64 now.
- Apple Silicon: the emulator's threads sleep when they wait instead of spinning, and run on the performance cores. PCSX2's sleep on macOS converted its deadline the wrong way round and slept about 1700 times too short there, so every wait for a deadline was a busy loop; the frame limiter also spun out the last millisecond or two of every frame. The CPU, GS, VU and software-renderer threads now ask macOS for the user-interactive priority, which keeps them off the efficiency cores. Cooler and steadier, with the same speed.
- New renderer paraLLEl-GS (Vulkan), from LRPS2: a compute-shader renderer of the GS that draws what the console would, with super sampling (up to 32x) and an experimental high-res scanout in place of upscaling. Its options are under Graphics. Chosen as the Renderer and used from the next start of the content; it needs RetroArch's Vulkan driver. A lightgun crosshair is not drawn with it.
- Windows: the OpenGL renderer starts. The GS thread's OpenGL context was never made current before its functions were loaded, so the GS device failed to open and the picture stayed black (Immersion95, issue #53).
- One frame less input lag, the same as standalone PCSX2: each frame is handed to RetroArch once the GS has drawn it. The core handed over the frame drawn before, one frame behind the input it was run with (Immersion95, issue #53). With the Software renderer it is two frames less: its frame was also read back one vsync late.
- The core names the DualShock 2's buttons and sticks to RetroArch (Cross, Circle, L1 and so on, on every controller port in use). Quick Menu > Controls lists and labels them, so a button can be remapped or left unbound (---) per game or per core; with Hide Unbound Core Input Descriptors on, that list was empty (cubatilles, #50).
- New option System > USB Mouse: PCSX2's USB mouse on USB port 1 or 2, moved and clicked with the frontend's mouse of the matching controller port, wheel included. For the games that take a mouse, as Police 24/7 for aiming (cubatilles, #50).
- OpenGL ES without dual-source blending (no `GL_EXT_blend_func_extended`, as on webOS and Mali): the hardware renderer runs, blending in the shader what needs a second colour output; it refused to start before (cscd98, #52).
- Frame Limiter on Frontend: the core hands RetroArch one frame's worth of sound per frame, and holds it back only when RetroArch's buffer is completely full. It handed over whatever was queued, in bursts, and held it back already at 90%, where RetroArch's macOS CoreAudio driver normally sits; its buffer swung between empty and full and the picture stuttered (spencersmitty, #46).
- Sound no longer stutters where a frame's samples fall on the next frame: the core padded a frame of silence into the running stream each time, meant only for the boot (in Ace Combat 04 some 23 times a second, about 37% silence on top of the game's sound), and the surplus kept RetroArch's buffer full so frames were held too. Now it pads only until the game's first sound (nobz226, #46).
- New option Patches > Cheats, off by default: the `.pnach` cheat files in `system/pcsx2/cheats/`, named after the game's serial and CRC as in standalone PCSX2, are applied. PCSX2 loaded them only with `EnableCheats` set by hand in `PCSX2.ini` (raidenii, issue #49).
- Frame Limiter on Frontend (RetroArch): a frame is held back only when the frontend's audio buffer is nearly full and the game is also ahead of the clock. The full buffer alone held frames on setups where it is small, which made games run slow with broken sound. The log has a line on the pacing for each 600 frames in which it had something to do. With low audio latencies the sound can still break up, from the frontend's buffer running empty: a higher Audio Latency in RetroArch and Audio Buffer in the core settle it (cubatilles, #48).
- New option System > Lightgun Crosshair: a crosshair drawn where the GunCon 2 is aiming, in a colour of your choice, with the software renderer too. Off by default (cubatilles, #47).
- GunCon 2: the calibration shot, which the calibration screen of the Time Crisis games waits for, is on Gun Trigger and Gun Reload held together, and on R3 of the gun's port. It was not on any input, so those screens could not be passed (cubatilles, #47).
- Windows: the core loads again where dxcompiler.dll is not installed. Since the merge of upstream v2.9.78 it needed that DLL just to load ("Failed to open libretro core", error 126), though only the Direct3D 12 renderer uses it; it is now looked for only when that renderer compiles a shader (cubatilles, #47).
- Linux: the core is built without the X11 and Wayland backends, which were for the standalone's own window, and no longer links libX11, libXrandr and libXi; it loads where X11 is not installed.
- Merged up to upstream PCSX2 v2.9.81-22. The core reports upstream's version, and logs it at start with the commit it was built from.
- Vulkan: context negotiation v2, with RetroArch's device wrapper.
- The frame is held while RetroArch's audio buffer is full.
- The translated core option texts compile again.

## September 2026

- Merged upstream PCSX2 v2.9.78.
- PCSX2's game patches are compiled into the core.
- The repository holds the core only: the Qt application, the updater, gsrunner, the unit tests, the developer scripts and the standalone's documents are removed.
- The core option texts are translated through libretro's Crowdin project.
- The GS is never built on a graphics API RetroArch did not give the core, the software renderer included.
- Audio is not handed to a frontend whose buffer is already full.
- The frame is handed over at the size the GS drew it, and the size stays steady between real frames.
- Cores for iOS, tvOS and webOS.
- The core's own releases stopped: it comes from libretro's buildbot.

## August 2026

- Merged upstream PCSX2 master of 19 August. The core reports upstream's version.
- OpenGL through RetroArch's own context instead of a copy through the CPU, surviving the context going away; the hardware renderer runs on OpenGL ES.
- Vulkan: the render interface is asked for every frame, so a context teardown no longer pulls it away; VK_KHR_push_descriptor is no longer required.
- The game database, the shaders and the fonts are built into the core; no resources directory is needed.
- Files are read through RetroArch's VFS.
- Cue sheets, and `.m3u` playlists with RetroArch's disc control.
- Skip Presenting Duplicate Frames as a core option.
- The audio buffer is as deep as a frontend needs, and the VM paces itself when the frontend does not.
- Android: the core builds, on libretro's buildbot too.
- Windows: the core builds with MinGW, with the C runtime linked statically.
- Linux x86_64: SDL3 and libjpeg are built into the core; libpcap is loaded at run time instead of linked.
- The from-source dependencies are built from CMake on every platform.

## July 2026

- Vulkan through RetroArch's hardware context, without a copy of every frame through system memory.
- ARM64: isztldav's dynarec advance, and a musl build fix.
- The core is no longer marked experimental.

## June 2026

- The core: Vulkan and OpenGL renderers, audio, pads, savestates, and core options for the renderer, internal resolution, BIOS and fast boot, later widened to the key graphics settings of the standalone.
- The core is named PCEE2.
- Rumble, analog axis scale and deadzone options, multitap for up to eight controllers, and GunCon 2 lightgun support.
- An aspect ratio option, with 16:9 reported for widescreen patches; the VM's real timing is reported (PAL 50 Hz, PSX mode 44.1 kHz).
- EE memory is exposed for achievements and cheats.
- A standalone `PCSX2.ini` is adopted when present.
- Logs go through RetroArch, and crash dumps stay out of its folder.
- The core survives content reloads and RetroArch's full deinit and init cycle.
- Dependencies are linked statically on Windows, macOS and Linux.
- ARM64: isztldav's EE, IOP and microVU dynarec, an interpreter mode option and per-CPU recompiler toggles, and a self-contained aarch64 build.
