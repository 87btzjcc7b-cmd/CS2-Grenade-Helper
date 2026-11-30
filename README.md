# grenade_helper

Standalone CS2 helper: **P** = crosshair raycast (where am I aiming), **O** = solve the
throw angle that lands a grenade in a sphere around that point, **I** = the same solve for
a **jump throw** (throw origin raised to the jump apex), and **J** = measure a real jump
(apex height + horizontal speed) so I stops guessing.
P's ray runs on a thread we create; every
O simulation runs **on the game's own thread** (see below).

### Repository layout

| path | what it is |
| --- | --- |
| `grenade_helper.cpp` | the whole tool (single source file) |
| `output/*.hpp` | cs2-dumper schema + module offsets; the source references these fields directly |
| `build.bat` | MSVC x64 build (calls `vcvars64.bat`, produces `grenade_helper.exe`) |
| `grenade_helper.cfg.example` | measured calibration defaults; copy to `grenade_helper.cfg` to use them |
| `README.md` | this document |
| `.gitignore` | keeps build output, logs and the local `grenade_helper.cfg` out of git |

Build output (`*.exe`, `*.obj`), runtime logs and the local `grenade_helper.cfg`
are generated and are deliberately not tracked.

### Offsets

Schema fields and module RVAs come straight from the checked-in cs2-dumper headers:

- module offsets: `output/offsets.hpp`
- entity fields: `output/client_dll.hpp` (server schema is available in `output/server_dll.hpp`)
- everything the code reads/writes is aliased in `coff` / `srv` / `soff`; no schema number is copied by hand

Offsets that are **not in the SDK dump** and therefore stay local:

| owner | offset | meaning |
| --- | --- | --- |
| `CGrenadeTracer` | `+0x10B4` | fuse type / `m_iType` (decoy == 2 stops on first contact; used by `--simtest`/`--arcmatch`) |
| `C_CommandContext` | `+0x04` | player slot dword |
| `CGameTrace` | `+0x84` / `+0xAC` / `+0xBB` | endpos / fraction / start-solid |
| client.dll global | `0x2221B10` | physics-query world pointer |
| client.dll global | `0x24C0138` | `sv_grenade_trajectory_prac_pipreview` cached convar pointer |
| client.dll global | `0x24C0148` | grenade collision-mode convar pointer |

Function and vtable RVAs are also outside the schema dump; they live in `coff::fn*` / `coff::vt*` and `srv::fn*`.

### Recovering the three `client.dll` globals after a game update

All three are static qword slots in `client.dll`'s `.data`. Rebase the IDB to
`0x180000000`; the value in the slot is a pointer, and the two ConVar slots are
read through `*(uint8_t*)(ptr + 0x58)`. Do not carry the old absolute addresses
over — rebuild the RVA from the new slot address:

```text
new_off = slot_va - 0x180000000
```

then update `coff::offWorld` / `coff::offPipreview` / `coff::offCollisionMode`.

#### `offPipreview` — `sv_grenade_trajectory_prac_pipreview`

1. Open the Strings window, find `sv_grenade_trajectory_prac_pipreview`, and
   follow its xrefs to the ConVar registration block. The static ConVar block is
   in `.data` (old build: object at `0x1824C0130`).
2. The slot read by the preview is the qword right after that block (old build:
   `0x1824C0138`). Read the qword, then verify the cached byte at `+0x58`:
   it is `0` while the convar is `0` and non-zero while it is `1`. That is the
   exact byte `PreviewQueueLikely()` tests.
3. Cross-check by xrefs: in the old build only the per-frame preview
   `sub_1807DF300` and `sub_1807D5F30` read it, both with the shape:

   ```asm
   mov  rax, cs:qword_1824C0138
   cmp  byte ptr [rax+58h], 0
   jz   ...
   ```

4. Live check: run `grenade_helper.exe --check`; it prints
   `preview gate qword_1824C0138 = 0/1`. Toggle the convar in game and the
   printed byte must flip.

#### `offCollisionMode` — model hull vs `+-2u` AABB

1. Locate the grenade sim function `sub_1810CC840`. Easiest hooks:
   - xref the source-line string `...client\cstrike15\grenade_tracer.cpp:400`,
     or the model string `models/dev/grenade_trajectory/grenade_target.vmdl`;
   - or scan for the fuse read `*(int*)(tracer + 0x10B4)` followed by
     `SetMoveType(tracer, 10, 0)`.
2. Inside that function, after the fuse computation, find the collision branch:

   ```asm
   mov  rax, cs:qword_1824C0148
   cmp  byte ptr [rax+58h], 0
   jz   use_aabb
   ; non-zero: model hull
   call sub_180B96D30        ; args include 0x8000100000, 0x200003001
   jmp  after
   use_aabb:
   ; zero: simplified box
   call sub_180B95EE0        ; mins=(-2,-2,-2), maxs=(2,2,2), 0x8000000001
   after:
   ```

   The qword loaded by that `mov rax, cs:...` is `offCollisionMode`.
3. Verify the qword points to an object whose `+0x58` byte is `0` or `1`.
   In the old build it sat at `0x1824C0148` (16 bytes after the preview slot),
   but confirm it from the branch above rather than by adjacency.
4. Live check: `--check` prints `grenade-sim collision: model hull / +-2u AABB`.
   You can also use `--hulltest` to flip the byte and confirm it changes and
   restores.

#### `offWorld` — physics-query world pointer

1. Find the trace core `sub_180A19830` (6 args:
   `world, shapeDesc, start, end, filter, result`; result has fraction at
   `+0xAC` and all-solid at `+0xBB`). Its wrapper `sub_180A194E0` takes
   `(world, entity, start, end, filter, result)`.
2. In the wrapper/call site, the first argument is loaded as:

   ```asm
   mov  rcx, cs:qword_182221B10
   call sub_180A194E0
   ```

   That qword is `offWorld` (old slot `0x182221B10`).
3. Verify it is non-zero and that dereferencing it yields a live object
   (vtable-ish first qword, pointer fields at `+8`, `+0x10`). The attach log
   prints `offWorld slot ... -> ... ; [0]=... ; [8]=... ; [+0x10]=...` for a
   quick sanity check.
4. Note: after P was switched to `server.dll`'s `cast_ray`, normal P/O/I no
   longer pass this pointer anywhere; it is only used by the attach diagnostic.
   If the client-side trace path is not restored, this slot does not need to be
   recovered for normal operation.

## Build

Requirements: Windows x64 and Visual Studio (2019/2022 or newer, MSVC) with the C++ workload.

```
build.bat          :: finds vcvars64.bat (vswhere), then cl -> grenade_helper.exe
```

The build is a single translation unit and a single console binary; it links only
`user32.lib`. Nothing is injected into the game: the tool attaches with
`OpenProcess` and runs its calls through a small `CreateRemoteThread` thunk plus a
game-thread queue (see below).

## Run

```
grenade_helper.exe                 attach to cs2.exe, hotkeys P / O / I / J, END quits
grenade_helper.exe --scan          print the game's CGrenadeTracer entity, then exit
grenade_helper.exe --simtest       only exercise the game-thread sim, then exit
grenade_helper.exe --jobtest       hand one call to the game thread, report the latency
grenade_helper.exe --once          one P and one O, then exit
grenade_helper.exe --patchtest     install / verify / restore the callback hijack
grenade_helper.exe --blobtest      run the blob against a local job, no game needed
grenade_helper.exe --params        print the throw inputs the preview uses, then exit
```

| option | meaning |
| --- | --- |
| `--pid=N` | attach to this pid instead of cs2.exe |
| `--radius=N` | landing sphere radius in units (default 24) |
| `--throwvel=N` | grenade throw velocity (default 750) |
| `--gravity=N` | gravity used by the analytic seed (default 320) |
| `--jumph=N` | apex height used by I (default 55.83); J sets it from a real jump |
| `--jspeed=N` | horizontal launch speed for I (default: live pawn velocity); J sets it from a real jump |
| `--point=x,y,z` | use this target instead of the P ray |
| `--params` | dump eye / trace start / velocity / view angles / throw speed, then exit |
| `--max-evals=N` | simulation budget per solve (default 12000; candidates are batched, so a few hundred cost only a handful of frames) |
| `--ray=pitch,yaw` | override the eye angles (debug) |
| `--no-mark` | kept for compatibility; P always runs the server `cast_ray`, so it always paints the marker |
| `--no-apply` | after O, do not apply `setang` + read the game's own preview (no preview check line) |
| `--slot=N` | server player slot for the direct `cast_ray` / `setang` path (default: auto from the local controller) |
| `--hull` / `--aabb` | force the model-hull / +-2 u box collision path (default: follow the byte the game uses) |
| `--spawn=create` | call the game's Spawn() when no tracer exists (can kill cs2) |
| `--sendcmd=LINE` | debug: push one raw console line into the game and exit |
| `-v` | print every hijack / queue step |
| `--rest-slop=N` | let the resting point sit up to N u beyond `--radius` (default 8) |
| `--vtol=N` | vertical tolerance when scoring a resting point (default 40; `--exact` sets 0) |
| `--no-seed` | ignore the current crosshair and solve target-anchored only |
| `--elast=N` / `--no-elast` | force / leave alone the bounce elasticity used by the sim |
| `--savephys` | measure the held grenade's elasticity / friction / gravity and save them to the cfg |
| `--evalang=P,Y` | evaluate one explicit aim (pitch,yaw) and report its rest, then solve |
| `--waittracer=N` | with `--evalang`, poll for a tracer for up to N tenths of a second |
| `--jump` / `--jumpvz=N` | with `--evalang`, apply the jump model (apex + release vz) |
| `--exact` | strict 3-D scoring (same as `--vtol=0`); `--keep-draw` leaves the sim's draw tail alone |

Diagnostics (each prints and exits): `--scan`, `--params`, `--check`, `--jobtest`,
`--blobtest`, `--patchtest`, `--arcmatch`, `--follow`, `--simtest`,
`--simtrace`, `--gp`, `--previewdiff`, `--hulltest`.

## How it works

P: `pawn -> m_pGameSceneNode -> m_vecAbsOrigin` + `m_vecViewOffset` = eye,
`m_angEyeAngles` -> `AngleVectors` -> `end = eye + fwd * 8192`, then
`sub_180A194E0(world, pawn, start, end, CTraceFilter, result)` with the exact filter
the game builds in `sub_1807C5CE0` (vtable `0x1AD6618`, mask at +0x08, group/attr at
+0x20/+0x30, `-65536` at +0x32, `3840` at +0x36, `4`/`0x49` at +0x38/+0x39).
Hit point = `result + 0x84`, fraction = `result + 0xAC`.

O: analytic ballistic seed + 5x5 coarse grid + extreme-pitch sweep + 8-neighbour pattern
search (1 deg -> 0.02 deg) + a final **dense 0.05 deg lattice** (+-0.5 deg) around the winner
that takes the minimum of the discrete resting distance directly (the landing is a staircase
in the aim angle, so a gradient search alone stalls a few units short). It keeps going until
the rest is within 1.0 u or the budget runs out. Every candidate is evaluated with the game's own code: `sub_1807C5CE0` (angle and
strength -> real throw origin + velocity) then `sub_1810CC840` (the same full-tick
grenade simulation the `sv_grenade_trajectory_prac_pipreview` preview uses: 1/64 ticks,
two 1/128 sub-steps, gravity `sv_gravity * m_flGravity`) - the
sim keeps running through every **bounce** until the grenade settles. The score is the
tracer's resting `m_vecAbsOrigin` after the sim returns, so O/I aim the bounce
*outcome* at the target, not the first impact.

The sim's collision body comes from the cached byte at `qword_1824C0148+88`:
**1** = the tracer's real collision model (`sub_180203A80` + `sub_180B96D30`),
**0** = a flat +-2 u AABB (`sub_180B95EE0`).  This is the *same* byte the live preview
reads, so this tool **follows it** - that is what keeps our simulation byte-for-byte
identical to the preview instead of silently simulating a different collision shape.
Here the game's byte is 0, i.e. the fast AABB.  `--hull` / `--aabb` force a path only
for experiments. (A target on a wall/ledge has no resting
solution; only then does it fall back to the arc's closest approach.) A solution prints a
ready-to-paste `setang <pitch> <yaw>` line. Then, unless `--no-apply`, it also applies that
angle through the server's own view-angle setter and, a few frames later, reads the arc the game's
**own preview** leaves on the tracer, printing `[O] game preview (after setang): rests X Y Z`
with the delta against our prediction. So one O press gives you all three numbers - target,
our predicted rest, and the game preview's rest - side by side. `--no-apply` turns the
setang+read off (it still prints the preview arc that was on screen when you pressed O).

I: the same solver for a jump throw. A CS2 jump peaks at about 55.83 u, where the vertical
speed is ~0, so I raises the throw origin (eye and trace start) by `--jumph` (default
55.83 u), zeroes the inherited vertical velocity and runs the identical solve - use it for
a spot only a jump throw can reach.

Accuracy note: the landing of a real jump throw is dominated by the **horizontal** velocity
you carry into the release, because the grenade inherits 1.25x it. The game's stashed
velocity (what O uses) is captured while you stand still, so for I the tool reads the live
pawn velocity `m_vecAbsVelocity` (vertical part dropped) instead. Press I in the state you
will actually throw from:

* in-place vertical jump -> press I while standing still (horizontal speed ~0);
* running jump -> press I while running at the speed you will jump with, or pass
  `--jspeed=N` to force that speed (applied along your view's horizontal forward).

The banner prints the apex height and the horizontal speed the solve assumed, so a mismatch
with the real throw is easy to spot. You must jump and release exactly at the apex for the
prediction to line up; releasing early changes both the height and the inherited vertical
speed.

**Measure it instead of guessing (J):** press J, then jump. If you have a grenade
out, prime it (hold LMB) and release at the apex; the tool does **not** poll position and
differentiate it (that was off by a few ms and gave bad speeds). Instead it reads the
game's own **stashed throw parameters** - the exact vectors the per-frame preview uses
(`m_vecStashedVelocity 0x1F7C`, `m_vecStashedGrenadeThrowPosition 0x1F64`,
`m_bGrenadeParametersStashed 0x1F54`) - and grabs the last snapshot at the release frame.
That gives the true inherited velocity (horizontal speed **and** vertical speed) and the
real rise of the eye above standing height. Both are fed into I (unless you overrode them
with `--jumph` / `--jspeed`), and the raw vector is printed so you can see exactly what
the solve assumed. The three values (apex, horizontal speed, release vz) are written to
`grenade_helper.cfg` (a `grenade_helper.cfg.example` with the measured defaults ships
in the repo - copy it to `grenade_helper.cfg` to start from those numbers) and loaded
automatically on the next launch, so a calibration
survives a restart; `--jumph` / `--jspeed` still override the file, and a fresh J
overwrites it. With no grenade out, J just measures the jump apex. Flow for a spot-on
jump throw: **J (jump + release with the grenade) -> I -> setang**. Measure while moving
the way you will actually throw; standing still measures an in-place jump.

## Bank shots: the second pass sweeps a full circle around your view

The solver's normal sweeps are anchored on the **bearing from the eye to the target**,
which is right for a direct throw but blind to a *bank shot* - throwing at a side wall
and letting the grenade bounce onto the target. Such a shot's yaw can be tens or even
a hundred degrees away from the target bearing.

So if the first pass cannot leave the grenade resting within `radius + rest-slop`
(default 24 + 8 = 32 u), a second pass runs with the **current view direction as its
centre**:

1. **full-circle sweep** - yaw `aimYaw - 180 deg ... + 180 deg` in 4 deg steps
   (90 directions) x 12 pitches (`-60 ... +55 deg`), 1080 candidates; keep the best
   resting point;
2. **local pattern search** - 8 neighbours around the winner, step `2 deg -> 0.05 deg`;
3. **dense staircase lattice** - `+-0.5 deg` at `0.02 deg` (about 2600 candidates)
   around the winner, taking the minimum discrete resting distance.

The yaw that wins is therefore often *not* the direction of the target - that is
expected for a bank shot. The log prints
`[solve] first pass stopped at ... - retrying with a full-circle sweep around the view`
and `[solve] circle sweep: best ... at yaw ... pitch ...` when this pass runs. It is
only triggered when the direct solve fails, so ordinary direct throws are unaffected.

## Why the sim runs on the game thread

Everything the preview sim touches belongs to the game thread:

* the tracer entity itself - the per-frame `cl_sim_grenade_trajectory` callback
  (`client.dll+0x10D9450`) reuses it and runs the same `sub_1810CC840` every frame;
* the global frame clock `off_18222AAD0` - the sim writes `[12]=curtime`,
  `[13]=frametime`, `[17]=tick`, `[20]=0`, `[22]=tid` and only restores them on the way
  out, so a foreign thread makes the game read a curtime seconds in the future;
* the preview polyline inside the tracer - a heap vector (`count` at +0x10D0, array at
  +0x10D8, 24 bytes per point, each point its own `g_pMemAlloc` block).
  `sub_1810D28F0` frees every point and `sub_1810C9930` appends new ones on every call,
  so a foreign thread freeing points while the renderer walks the same array is a
  use-after-free - it took cs2 down with `0xC0000005`, fault offset `0x0`.

Calling in from our own thread therefore cannot be made safe by parking things, so the
work is handed to the game thread instead:

1. a 14-byte `jmp qword ptr [rip+0]` -> blob is installed at the entry of both the real
   per-frame preview `sub_1807DF300` and the `cl_sim_grenade_trajectory` command
   `sub_1810D9450`. It is published safely: byte 0 is first stored as a one-byte
   `0xC3` (atomic park), bytes 1..13 are written, `FlushInstructionCache` runs, and only
   then byte 0 becomes `0xFF`. The game thread sees either the park or the complete jmp.
2. the blob (~293 bytes, built by a tiny assembler into the scratch page) walks a queue of
   `{fn, a1..a9, xmm0, xmm1}` entries, calls each one, and for entries flagged `&1`
   copies `tracer->[+0x330]->[+0xC8]` into the entry. For entries flagged `&2` it also
   verifies, on the game thread and microseconds before the call, that
   `*(uint64_t*)a1 == base + 0x1D0BB98` (the expected vtable is carried in the entry at
   +0x70); on a mismatch it sets `JOB_BAD` and skips the call, and our thread re-resolves
   the tracer and retries the batch. That closes the ~16 ms race in which a pooled tracer
   could be recycled between our health check and the call - the exact fault that used to
   land in `SetAbsOrigin` at client.dll+0x22B163. The blob never runs the original body,
   so the preview simply freezes for the duration. `--blobtest` executes the very same
   bytes against a fake job in our own process (9-argument call, the landing sample, and
   both the guard-pass and guard-block paths), so the machine code is checked before it is
   ever pointed at cs2.
3. our thread writes the queue, raises the run flag and waits for the done flag. One
   batch carries up to 31 candidates (62 entries); a batch is drained inside a single
   game frame.

The blob preserves `rbx/r12/r13/r14` and only touches volatile `xmm0/xmm1/xmm2`, keeps
the stack 16-byte aligned for its calls, and `ret`s straight to the callback's caller
with the stack exactly as it found it.

If the game never calls the callback (no grenade in hand, or
`sv_grenade_trajectory_prac_pipreview 0`), O times out after 4 s and says so -
`--jobtest` reports the same thing in one line.

## Where the tracer comes from

`sub_1810CBA90` is `CEntitySpawner<CGrenadeTracer>::Spawn`. It allocates an entity out of
the entity system, which only the main game thread may touch - calling it from a thread we
create takes cs2 down within a frame (`CreateRemoteThread` then fails with 5 because the
process is already terminating).

So O never spawns it from our thread. It gets the tracer the way the game does:

* `vfunc 0xD58` on the weapon returns the entity index the preview passes to
  `CEntitySpawner<CGrenadeTracer>::GetOrSpawn`;
* `sub_1810CBA90(index, 0)` - the GetOrSpawn call itself - is queued to the game thread
  (the same blob the sims use), so the spawn happens on the only thread allowed to do it,
  and it returns the live tracer the preview would have simulated.

That is the primary path (`TracerFromGame`). If the queue is not being serviced - the
player is not holding a grenade, so the preview never runs - O falls back to scanning the
entity list: `list = *(client.dll + dwEntityList)`, `chunk[g] = *(list + 8*g + 0x10)`,
`entity = *(chunk[g] + 0x70*(idx & 0x1FF))`, matched on the vtable
`??_7CGrenadeTracer@@6B@ = base + 0x1D0BB98`. That is a pure read and safe from any
thread, but it only proves that *some* entity carries that vtable.

The tracer is a pooled entity, and a released slot keeps the vtable for a while before the
allocator hands the memory out again. `SetAbsOrigin` opens with `mov rax,[rcx] ;
call [rax+0x290]`, so handing `sub_1810CC840` a stale pointer faults *inside client.dll*
at offset 0x22B163 - cs2 dies with 0xC0000005 and no message from us. `TracerHealthy`
therefore checks the vtable **and** the scene node (`m_pGameSceneNode` at +0x330 must be
non-null and its first qword must be client.dll code) before every batch, and re-resolves
through `TracerFromGame` first, `FindTracer` second. `--scan` tells you whether a tracer
exists at all.

## Showing the hit point (P uses one server cast_ray call for everything)

P no longer re-implements the ray in client.dll. It calls the **server-side** implementation
of `cast_ray` at `server.dll + 0xD169B0` on a private stack, so the game runs its normal
raycast, prints the hit entity/position and draws its own hit marker, and the same call hands
us the exact hit point out of its `CGameTrace` result. Both the target and the marker now
come from server.dll.

This deliberately does **not** go through the console command path. The public command
callback is wrapped by engine2's `sv_cheats` dispatcher; the implementation behind it is
not. The callback resolves the player itself from a `CCommandContext` (`server + 0xCB4510`
reads the player slot at `ctx + 4`), so all we pass is a small context block:

    0x180D169B0(ctx, 0)        // ctx + 4 = player slot, auto-detected from the local controller

The private stack lets the call return normally and still leaves the trace result at
`top-0x2D0`; we read hit point `result+0x84`, fraction `result+0xAC` and startSolid
`result+0xBB`. When the grenade preview is running the call rides the same game-thread blob
queue used by the sim; otherwise it falls back to a plain remote thread. `--slot=N` overrides
the player slot if auto-detection is wrong.

`--sendcmd=LINE` (debug) still pushes a raw console line into the engine command buffers
and exits; that path is separate and is still subject to `sv_cheats`.

## Commands refused by `sv_cheats` (and the direct implementation)

`setang` and `cast_ray` are cheat-protected when run as console commands. When the
server's `sv_cheats` is 0 the engine dispatcher answers `SV: Cheat command '...' ignored`.

grenade_helper no longer goes through that dispatcher:

- **cast_ray** -> `server.dll + 0xD169B0(ctx, 0)` (the callback body itself has no
  `sv_cheats` check).
- **setang** -> resolve the server pawn with `server + 0xCB4510(ctx)`, then call the plain
  view-angle setter `server + 0xD0A050(pawn, &QAngle{pitch,yaw,roll})`. That setter writes
  `[pawn+0xBC8]` (pitch/yaw) and `[pawn+0xBD0]` (roll) and does not read `sv_cheats`.

Both calls use `CreateRemoteThread`; when the preview callback is alive they ride the
game-thread blob queue so they execute on the thread that owns the engine/server globals.


## What the throw actually starts from

The preview does not derive the throw origin from the scene node. It calls
`sub_1808CD610(pawn, &angles, &eye, &start, &vel, 1)`, and with that last argument set
to 1 the function returns the **stashed grenade parameters** straight off the pawn:

| field | offset | meaning |
| --- | --- | --- |
| `m_vecStashedGrenadeThrowPosition` | 0x1F64 | eye / throw position |
| `m_vecStashedGrenadeThrowPawnCenter` | 0x1F70 | trace start (the pawn centre, ~28 u under the eye) |
| `m_vecStashedVelocity` | 0x1F7C | velocity inherited at 1.25x |

O used to compute the eye itself (which happens to match) and then pass **the eye** as the
trace start and `m_vecAbsVelocity` as the inherited velocity. Both are wrong: the 16 u
pull-back trace runs from the pawn centre to 16 u in front of the eye, so anything between
your chest and your crosshair (a ledge, a crate, the ground on a slope) changes the spawn
point, and the inherited velocity is the stashed one. `--params` prints all four vectors
next to the scene-node eye so the two can be compared in one line.

The throw speed is likewise not a constant: `sub_1807C5B10` asks the weapon
(`vtable + 0xBC8`, a float return) and hands the result to the throw calc. O queries it
instead of assuming 750.

## Notes / caveats

- client.dll RVA table lives in `namespace coff` at the top of grenade_helper.cpp; it is
  pinned to md5 `fe19deefe49e737e24281028a850fce3` and has to be refreshed after a game
  update.
- O only works while a grenade (def 43..48) is the active weapon: it needs
  `m_flThrowStrength`, the throw speed and a `CGrenadeTracer`.
- During an O solve the HUD block of the sim tail (`sub_180C93A40`) is still skipped
  (5-byte jmp at 0x10CCC2F, restored right after the batch) because it is UI work that
  must not run in the middle of a queued batch.
- O does not draw a ring. By default it pushes the solved `setang` into the game so your
  own view (and the live preview) jumps onto the target, then prints where the game's preview
  lands; pass `--no-apply` to leave your aim untouched and only read the on-screen preview.
- Candidates are evaluated in batches (up to 31 throw-calc+sim pairs per game frame), so a
  few hundred candidates - the coarse grid plus the 0.05 deg dense lattice - run in only a
  dozen or so frames, i.e. a couple hundred milliseconds during which the preview does not
  update. Only the final winner is re-run alone to sample its arc for the bounce/close-approach
  report.

## Bounce fidelity (why the first landing was right but the roll was not)

The sim we drive reuses the game's own `CGrenadeTracer`. On impact the engine
reflects the velocity in `sub_1810D2AC0` and then multiplies it by the tracer's
`m_flElasticity` (`+0x53C`). A fresh tracer carries `0.0`, so the reflected
speed is zero and the grenade dies on the very first contact - that is the
"bounces only once" symptom, not an engine limit. The resolver itself supports
any number of bounces (it only stops when |v| < 20 u/s or the fuse runs out).

The tool now fixes the elasticity **on the exact tracer the solver is about
to simulate**, inside `EvalBatch`, right after it adopts the tracer the game's
own spawner hands back.  That ordering matters: the value used to be written to
whatever `FindTracer` returned first, and `EvalBatch` could then swap in a
different (freshly spawned, elasticity `0`) tracer - so the sim silently ran on
a dead-bounce copy and the prediction collapsed to the first impact.  The value
is restored when the solve ends.

Source priority: `--elast` > the tracer's own value (the preview copies it from
the real projectile) > `elast=` in `grenade_helper.cfg` > the held grenade > `0.45`.  An **in-hand item reports
`1.0`** for `+0x53C` (an unused item default, not a bounce coefficient), and
copying that gives a perfectly elastic ball that never settles, so anything
`>= 0.99` or `<= 0.02` is treated as "no usable value" and `0.45` is used
instead.  Run `--params` to read the raw numbers
(`[params] elasticity: grenade-in-hand X  tracer Y`).  Options:

- `--savephys` measure the held grenade's elasticity/friction/gravity and persist them
  to `grenade_helper.cfg` (loaded on the next launch; `--elast` still overrides).
  On a live primed grenade it read **elasticity 0.450, friction 0.200, gravity 0.400** -
  those are now the defaults in the cfg.
- `--elast=N`  force a specific elasticity (try 0.3 - 0.6 to match feel)
- `--no-elast` leave the tracer untouched
- `--simtrace` run one sim and dump the trajectory the engine recorded
  (`tracer+4304` polyline count, `tracer+4312` point arrays) plus the number of
  up/down reversals (= bounces), so you can compare it with a real throw.
- `--gp` (hold the grenade in game) prints the live tracer's
  moveType/moveCollide, elasticity/friction/gravity, and dumps **the arc the
  game's own preview drew on that tracer** with its bounce count - the ground
  truth to compare ours against.

## The live preview suppresses bounce when the shared tracer is left at elasticity 0

There is one more trap that makes the *in-game preview itself* look like it ignores
bounce for a shot you just solved.  The per-frame preview and our solver drive the
**same** pooled `CGrenadeTracer`.  To simulate, the solver writes a usable
elasticity (0.45) onto that tracer, then (before this fix) restored the raw original
value - which on a freshly spawned tracer is **0**.  With elasticity 0 the bounce
resolver `sub_1810D2AC0` kills the velocity on the first contact, so the live preview
then stops showing bounces until you **switch the throwable**, which respawns the
tracer with a sane value and the preview "suddenly considers the bounce" again.

Fix: `RestoreElast` never hands the tracer back at an unusable elasticity - if the
original was 0 (or >= 0.99) it leaves the sane value (0.45 / the cfg) instead, so the
live preview keeps bouncing and matches the real thrown grenade.

`--previewdiff` proves it live: hold a pinned grenade with the preview on and run it.
It prints the game preview landing, our sim landing (with the elasticity we used), then
**forces elasticity 0.45 and re-reads the preview** - if the number moves, the game's
preview was being suppressed by a zeroed tracer elasticity.

## How the preview fully accounts for the bounce, per grenade

Reverse-engineered from `client.dll` (`sub_1807DF300` the per-frame preview, `sub_1810CBA90`
the tracer spawner, `sub_1810CC840` the simulator, `sub_1810D2AC0` the bounce resolver):

1. The preview never reads the weapon's physics. It only asks the spawner for a
   `CGrenadeTracer` whose entity key `grenade_type` = weapon vfunc 3416 -
   **that is the per-grenade part**: the key picks the tracer's model / collision hull
   for the grenade actually in hand.
2. `sub_1810CC840` resets the tracer and builds its collision body from the global byte
   at `qword_1824C0148+88` (real hull vs +-2 u AABB), then runs 1/64 ticks (two 1/128
   sub-steps) with gravity `sv_gravity * m_flGravity` until the fuse burns out.
3. Each impact goes through `sub_1810D2AC0`: mirror the velocity about the surface
   normal (`sub_180BA75A0`, e=2.0), multiply by the tracer's `m_flElasticity` (+0x53C,
   0.45 on the stock tracer), add base velocity, and **keep simulating** - it only
   zeroes the velocity when |v| drops below 20 u/s (|v|^2 < 400) or the fuse expires.
   So the stock preview bounces many times, for every grenade type.

Because the tracer already carries the grenade-specific hull and the class-default
physics, the only way to reproduce the preview exactly is to **drive the very tracer the
game built for the held grenade** (the tool does - `TracerFromGame`) and **leave the
collision byte alone** (the tool now follows it).  Forcing the byte to the model hull was
what used to make our arc diverge from the preview and stop after the first bounce.
Use `--gp` (game arc + bounce count) and `--simtest --simtrace` (our arc + bounce count)
on the same held grenade to confirm they now agree.

## The current aim is evaluated first, and I always synthesises the jump

Two changes make O/I land where the game's own preview lands:

* **Seed = your crosshair.**  `SolveThrow` now evaluates the angle you are already
  aiming at before any sweep.  When that aim is already inside the real solution basin
  (which is often under 0.1 degree wide for a target on a small ledge surrounded by a
  pit), the coarse sweep no longer throws it away - the local refinement starts from the
  right basin and converges.  Pressing O/I while roughly on the shot now returns a
  within-radius angle instead of "no solution in budget".
* **I always synthesises the jump.**  You never charge mid-air, so there is no airborne
  state to read: I unconditionally raises the release point by the calibrated apex and
  gives the calibrated release vz (J calibration), building the jump on top of the stash's
  standing eye/start.  Reading the stash velocity verbatim modelled a flat standing throw
  (the log showed `hspeed 0 vz 0`) and under-threw into pits.
