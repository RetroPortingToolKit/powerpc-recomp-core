# powerpc-recomp-core

The `function-native` positional `WAIT_ENTRY WAIT_DIGEST CLOCK_DIGEST` group
accepts `0 0 0` to omit the timebase-wait replacement while still supplying
thread continuation hooks. Partial zero groups remain invalid. Thread hooks
are independently checked against the original code.

Function ABI 5 retains the nonvolatile register bank and interpreter
continuation callback. Native calls and services publish complete architectural
state, including registers kept in C locals within a function. Missing code
transfers to the consumer callback; the consumer counts the miss and owns its
continuation policy. DOL and REL sources must be regenerated together for this
ABI. The callback does not compile code at runtime.

The host owns thread snapshots. Before native entry, seed r14-r31 in
`nonvolatile_gpr[register - 14]` and both lanes of f14-f31 in
`nonvolatile_fpr[register - 14]`. Before every thread resume or context switch,
restore the resumed thread's banks there, then set `resume` to its continuation.
The continuation token does not save registers. `thread_save` receives all 32
GPR locals; the nonvolatile FPR bank is published before that callback. Services
that run another guest thread on a fiber must preserve and restore these banks
per thread before returning to the suspended native body.

ABI 4 added DOL function byte ranges/digests (RELs use their linked catalog)
and calls `enter` before executing its body. A host can reject a changed function while retaining other
verified entries. `instructions` counts executed native guest instructions,
independently of the cycle coordinate in `work`. Slow callbacks must call
`dr_native_publish_frame` to publish the active C locals at `instruction_pc`
before leaving the stack. A fiber host preserves `frame` with the suspended
thread and restores it when switching back; generated wrappers restore their
caller's frame on ordinary returns and continuation unwinds.
Full publications clear the frame's unretired cycle suffix, so publishing it
again at a missing target preserves the already charged work coordinate.

ABI 5 requires regenerated DOL/REL bodies with FPU availability guards. When
`system` is provided, `DR_NATIVE_MSR_READ` must return the actual MSR, including
FP (bit 0x2000). Availability is cached only until the next call, service,
resume or system operation. An unavailable FP instruction (or inline FP-helper
group) publishes its current frame, excludes the unexecuted instruction from
the native count and calls the non-returning fallback with
`DR_NATIVE_MISS_FP_STATE`. The counted interpreter performs the architectural
lazy-FPU trap; integer-only functions do not require FP enabled. Hosts without
a system callback model a permanently enabled FPU. The register layout is
unchanged; consumers must reject ABI 4 generated sources to avoid stale guards.

ABI 6 adds call-return continuation entries and native FP-unavailable
delivery. Every catalog entry names a `DrNativeContinuations` set: the canonical
address after each guest call (except in functions with entry/scope observers or
REL transitions) and a `run` that enters the body there with complete published
state; set `continue_pc` to the point before calling it. A host resumes a
thread, an exception return or a frame wait at the nearest such point instead of
interpreting the rest of the caller. An unavailable FP instruction now publishes
complete state with its block suffix unexecuted and calls `fp_unavailable`; a
host that runs the guest's own FP-unavailable handler and returns true resumes
the body there. Without it, or when it returns false, the body misses with
`DR_NATIVE_MISS_FP_STATE` as before. A host that sets `msr` to its live MSR
lets the availability check read it directly instead of calling `system`.

ABI 7 adds an optional entry filter. With `enter_pages` set, a body calls
`enter` only when the bit for its 4 KiB page (canonical pc minus `enter_base`,
shifted right by 12) is set, or when the page is at or beyond
`enter_page_count`. A host whose live code differs from the catalog in a few
pages checks only those entries; without `enter_pages` every entry calls
`enter` as before.

`--no-instruction-state` (function-native and function-native-rel) omits the
ABI 4 per-instruction bookkeeping: no `instruction_pc`/`instructions` updates,
no `DrNativeFrame` of C locals and no wrapper frame save. Such bodies publish
complete state, `instruction_pc` and the unexecuted block cycles (`unretired`)
before every system operation, storage effect and FP-unavailable path, so a miss
from those sites still continues exactly; `dr_native_publish_frame` then only
retires `unretired`. Host memory callbacks get no frame and must not leave the
native stack. The DOL catalog exports `dr_native_instruction_state` and the
CMake manifests record `DR_NATIVE_INSTRUCTION_STATE` /
`DR_NATIVE_REL_INSTRUCTION_STATES` so a host can verify the selection.

## Hosts with a flat guest address space (Wii U)

`function-native-rpx MODULE NAME OUTPUT_DIRECTORY [--relocatable]
[--host-atomics] [--accept-unentered none|ADDRESS,...]` emits an RPX or RPL against `backend/native_function_flat_abi.h`. That ABI is versioned
separately and shares no layout with the ABI above, which it leaves unchanged.

- Guest address X is `mem+X` for all 32 bits. The host reserves 4 GiB and at
  least 64 KiB behind it, and leaves unmapped guest pages inaccessible: an
  access there is a host fault, and `instruction_pc` holds the guest PC. Loads
  and stores are inline and big-endian, without a call, range test or mirror.
  `DR_NATIVE_CHECKED=1` sends each access to the host's `dr_native_load*` and
  `dr_native_store*` functions instead, from the same generated text.
- `CPUState` is the register file and is complete at every call and callback.
- After each call a body compares `state.pc` with the address it would go on
  at and returns if they differ; the host's base loop dispatches `state.pc`.
  `DR_NATIVE_LEAVE` forces that when the address matches.
- Guest loads are plain accesses. Every local backward branch executes the
  compiler barrier `DR_NATIVE_LOOP`, so a loop that polls memory sees other
  writers. Do not compile bodies with link-time optimisation, and give every
  slice a finite `deadline`.
- Each entry has a gate byte. Setting it diverts direct calls as well, so a
  redirect or an invalidated function needs no change to generated code. A run
  of register save or restore helpers is an entry as well: callers inline it and
  test its gate first.
- `lwarx` and `stwcx.` keep the reservation in `CPUState`, which is right while the
  host runs one guest thread at a time. With `--host-atomics` they call two functions
  of the host (`native_function_flat_atomic.h`), for one that runs the guest's cores
  on several of its threads. `lfd` and `stfd`, also those of an inlined register save
  or restore, are then one access of the host if the address is a multiple of eight
  (`native_function_flat_double.h`); otherwise, in checked builds and for paired singles
  they stay an access per word. Only the files that have such an instruction change;
  the ABI and `native_module.h` do not. The other generators do not have the option.
- A file whose text stays the same is not written again, so a build compiles only
  what differs after a change of the generator or its options.
- `native_module.h` binds the shards to one `DrNativeModule`: entries, gates,
  imports, exports and, with `--relocatable`, operands and the load bias. The
  output carries the ABI version it was generated for, as text, and does not
  compile against another one.
- Compile without FP contraction or fast-math. Results match `cpu/cpu.c` built with
  `-DDOLRECOMP_EXACT_FUSED=ON`; FPSCR status bits are not updated. That option is off by
  default and for GameCube and Wii: without it the shared helpers trust the library's
  `fma`, ignore the non-IEEE mode in fused operations and can lose a NaN in frC, as
  before. An interpreter beside this code also defines `DR_INTERPRETER_EXACT_FLOAT`;
  `powerpc/interpreter.inc` says what still differs.
- With FPSCR[VE] or [ZE] set, an invalid operation or a division by zero leaves frD as it
  was, a pair as a whole. No program exception is raised, and the enable bits for
  overflow, underflow and inexact results do nothing.

The relocations of a module decide what is compiled. A field in the file may hold
anything, so `rpx_module_link` first writes every relocation to the module's own
symbols at the link addresses; a branch that cannot reach stops the build. Words
and fields that only the loader knows come from the loaded image: an operand, or
the interpreter for a whole word. A host that loads a module at its link
addresses has to apply the same relocations to guest memory.

`native_report.txt` lists the code that relocations, direct branches or recovered
tables name and that the host can enter neither at a function nor inside one,
with everything that names it, and each `bctr` whose targets are not all known.
The interpreter would run the code there. `--accept-unentered` names the places
that are known and accepted, as addresses of eight hexadecimal digits with commas
between them, or `none`: the command fails when the module has others or lacks
one of them. The report also lists each `bctr` that calls a function through a
pointer, the addresses entered inside a function, where a branch from another
function leaves to the host's base loop and goes on there, and the functions that
end without a branch. Those call the next function as a tail call.

The host can come in at a function's start, behind each call, at each loop head
and at each address inside that the module names. A body assumes nothing about
registers at any of them.

Discovery reads code pointers from relocations and recovers the Green Hills
switch, a run of branches behind its `bctr`, and the shared runs that restore
registers through r11, which functions enter by a tail branch. It also recovers
GCC's switch, a table of distances from itself. Distances (`R_PPC_REL32`, which
elf2rpl splits into two halves) name no function. An arm of such a switch may
begin with a prologue of its own and stays a part of its function.
`rpx_plan_create` also gives a loader the regions, relocations, import thunks and
exports.

`DR_NATIVE_ADDRESS_ALIAS`, `DR_NATIVE_LINK_BASE`, `DR_NATIVE_LINK_SIZE` and
`DR_NATIVE_MEMORY_BASE` set the link window and mirror bit of the ordinary ABI;
the defaults are the GameCube's.

`ppc_mfspr`/`ppc_mtspr` admit the Espresso registers when the PVR's upper half
is 0x7001: UPIR (1007, read only), HID4, BAT4-7, and the user-mode numbers
896-905 of GQR0-7, HID2 and WPAR.

The shared interpreter instruction bodies are in
`include/powerpc/interpreter.inc`, moved from gc-wii-core. Native dispatchers
use these after a compiled-code miss and count the work they actually execute.
`dr_interpreter` exposes the include paths. Consumers supply their live CPU
type, observed memory operations, cache/exception adapters and cycle-charge
operation before including the implementation. CPU layouts are not cast or
copied between runtimes. The existing decoder and architectural helpers remain
the instruction contract; an illegal encoding takes the guest exception.

Current licensing and the grant for existing owner contributions are documented in [LICENSE-SCOPE.md](LICENSE-SCOPE.md).

Shared PowerPC static-recompiler source package for GameCube/Wii low-level
recompilation projects. The initial consumers are gcnllr and wiillr.

The package contains instruction decoding, CPU semantics, code analysis and C
emission, with Gekko, Broadway and Espresso profiles. Consumers own their machine runtime,
devices, boot policy and generated-code registration. Existing container readers
and the `dolrecomp` command-line tool remain available for compatibility.

This is an extraction of the adapted DolRecomp compiler used by gcnllr, with
its existing instruction and code-generation sources preserved. It is not a
complete console runtime or a claim of Wii firmware/game compatibility.
See [extraction details](EXTRACTION.md).

## Build and test

Requires CMake 3.16 or newer and a C11 compiler. Zlib is optional for compressed
RPX input.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel 2
ctest --test-dir build -C Release --output-on-failure
```

Consumers can add this source directory with CMake and use the existing
`dr_cpu`, `dr_frontend`, `dr_analysis` and `dr_backend` library targets. Compiler
CPU-state helpers and the consumer runtime ABI are separate integration choices;
this package does not prescribe a console memory map or device implementation.

The registered CTest suite covers decoding, containers, dispatch, floating-point
semantics, Espresso consumer-bus routing and emitted-code compilation/execution. Firmware, games, generated
guest code and native saves are not included.

An experimental, default-off `DOLRECOMP_FP_GUARD_SCOPE=1` definition for generated
C shares the FP-availability gate across audited FP arithmetic/move spans.
Interior dispatch entries retain their own exact fault gate; memory, MSR,
branch and unknown boundaries end the proof. Relocated emission keeps its
original gates. Regenerate through the normal compiler before selecting this
flag. The default path remains the reference; generated shape alone does not
establish a title performance improvement.

## License and upstream

Imported copyright notices and the [GPL license](LICENSE) are preserved.
The compiler derives from [ExpansionPak/DolRecomp](https://github.com/ExpansionPak/DolRecomp)
through its gcnrecomp integration fork. See [provenance](UPSTREAM.md) and the
[original integration README](UPSTREAM_README.md) for attribution and history.
For the general-purpose upstream compiler, use the canonical DolRecomp project.

## Used by

Public repositories that pin this core as a submodule today:

- [gcnllr](https://github.com/mstan/gcnllr) — Nintendo GameCube
- [wiillr](https://github.com/mstan/wiillr) — Nintendo Wii

---

<p align="center">
  <sub><b>R.A.I.D. — Retro AI Development</b> · a Discord for AI-assisted retro reverse-engineering, decomp &amp; recomp</sub>
</p>

<p align="center">
  <a href="https://discord.gg/Ad9BwSzctP"><img src=".github/raid-discord.png" alt="Join the Retro AI Development (R.A.I.D.) Discord" width="200"></a>
</p>
