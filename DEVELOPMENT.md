# Developing PenumbraOverture.FPSFix

What the plugin does, and how a release is built and packaged:
[README.md](README.md). This file covers testing: recorded sessions replayed
unattended, and the frame trace used to measure judder. The working plans and
every measurement are in `research/docs/` (local, not tracked).

## Build

Visual Studio (MSVC x86) and its bundled CMake/Ninja:

```bat
"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat"
cmake -S . -B build-x86 -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-x86
ctest --test-dir build-x86 --output-on-failure
```

On the shared test machine, builds go through the agents' queue as ordinary
(non-atomic) jobs: `research\tools2\build.cmd` does the three steps above.

## Recorded test sessions

HPL1 has no input recorder, so the plugin records at the SDL boundary: every
value the game takes from `SDL_PollEvent` and `SDL_GetRelativeMouseState` in
each fixed tick, in call order. `rand()` (the game's MSVCR71 copy) is seeded
the same way at the start of every tick and before the load. The tick rate
never changes in any mode, so one recording replays the same in the stock
game, with the FPSFix, and with any experimental build.

```powershell
tools\session.ps1 record -Name refinery                   # from your newest save; F9 = marker, F11 = stop
tools\session.ps1 record -Name office -FromSave 'C:\...\save\spot\Old office ....sav'
tools\session.ps1 play -Name refinery                     # FPSFix as released; replays, compares, quits
tools\session.ps1 play -Name refinery -Profile stock      # every feature off (the game's own 60 FPS)
tools\session.ps1 play -Name refinery -Profile unlock     # render unlock only
tools\session.ps1 play -Name refinery -Set 'Features.ParticleInterpolation=false' -Repeat 2 -Label noparticles
tools\session.ps1 list
tools\session_batch.ps1 -Steps research\batches\<file>.psd1   # several playbacks as one queue job
python tools\analyze_frames.py research\runs\<run> [<run> ...] --session-only [--by-marker]
```

- **Start point.** In the main menu the plugin points the save handler's
  folder at a temporary session folder (autosaves never reach your slots),
  then does what the Continue button does: `cMainMenu::SetActive(false)` and
  `cSaveHandler::LoadGameFromFile`. Tick 0 is the tick after the load returns.
  Keep your hands off the keys until then.
- **Files.** `research\recordings\<name>.{sav,input,track,session.txt}`: the
  save, the recorded input, the camera pose after every tick, and how it was
  recorded. Each run goes to `research\runs\<time>-<action>-<name>-<profile>`:
  `plugin.ini`, `plugin.log`, `hpl.log`, `frames.csv`, `track.csv` and
  `session.result.txt`.
- **Checking a replay.** Playback compares the camera with the recording's on
  every tick and reports the largest distance and angle, the first tick more
  than 1 cm off, and call-order mismatches. A replay should report
  `camera_max_m=0`.
- **Settings that change a tick** must match the recording's. The mouse axis
  correction scales yaw, so playback always takes `MouseAxisCorrection` from the
  recording, whatever the profile.
- **Unattended recordings** (to test the recorder):
  `-AutoRecordSeconds 10 -AutoInput 'w:1-5;a:3-4;mouse=6/0:5-7;space:8-8.3'`
  holds keys and adds mouse counts on a schedule (seconds from tick 0) and stops
  by itself.
- **Queue.** `session.ps1` and `session_batch.ps1` submit themselves to the
  shared test queue as atomic jobs and wait, unless `-NoQueue` is given (inside
  a queue job). The queue app's profile `penumbra-overture/record` records a
  route by hand. A batch marks a step `DISTURBED` when processes started since
  the batch began used more than 5 CPU seconds during it; rerun those.
- Everything the run changes is put back afterwards: an installed plugin build,
  INI and log in the game folder, and the game's `settings.cfg`.

## Frame trace

`[Trace] File = <path>` (set by `session.ps1 play`) writes one CSV row per
presented frame: the present interval, the fixed ticks in the frame, the time
spent in `cUpdater::Update`, `cScene::UpdateRenderList`, `cUpdater::OnDraw`,
`cScene::Render` (including the plugin's interpolation) and
`SDL_GL_SwapBuffers`, the shown simulation time, and the session tick and F9
count. A background thread writes it.

`analyze_frames.py` reports per run (or per F9 segment): FPS, present
intervals, the **tick excess** (how much longer frames that run a tick are than
the others: the judder the render-thread plan targets), main-thread time per
part, and the **pacing error** (how far the shown time advanced minus how far
the present time advanced, per frame).

## Render thread switches

`[RenderThread] Enabled` is the only one a player needs. These exist for tests
(`-Set 'RenderThread.<key>=<value>'`):

- `Loop`, `Concurrent`, `Arena`, `DeferDeletes`, `CameraProxy`, `TwoLists`,
  `Lights`, `Effects`, `Skinning`, `Gui`: the parts; each follows `Enabled`.
- `StressMoves = N`: every N ticks the GL context goes to the main thread and
  back, as it does around a level load. A driver can lose an occlusion query in
  such a move; the game waits for its result without a limit, so the plugin ends
  that wait after 250 ms (`src/query_watch.cpp`) and logs it.
- `TestLostQueries = N`: treats every Nth occlusion query as lost.
