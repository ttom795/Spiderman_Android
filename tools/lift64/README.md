# lift64: x86-64 → C static recompiler (prototype)

Written for `Spider-Man.exe`
(PE32+, ImageBase 0x140000000).

| File | Purpose |
|---|---|
| `lift64.py` | PE loader, function discovery (.pdata plus call targets) and C emitter |
| `x64.h` | guest CPU model and flag/SSE helpers that the generated code uses |
| `coverage.py` | lifts a random sample of functions and reports unsupported instructions |
| `test/gen_test.py`, `test/harness.c` | differential host test: native bytes vs lifted C |
| `mnemonics.py` | mnemonic frequency (planning aid) |
| `ehinfo.py` | exception resume points per function (SEH `__except` targets, C++ catch continuations) |
| `rt/eh.c`, `rt/eh.h` | runtime side of exceptions: RaiseException, RtlUnwindEx, RtlVirtualUnwind and the rest, over the guest stack |
| `test/eh_harness.c`, `test/eh_test.py` | exception tests on real exe code (SEH, C++ catch, rethrow) and an unwinder check |

```
python3 -I lift64.py Spider-Man.exe --func 0x140048030 -o out.c
python3 -I lift64.py Spider-Man.exe --range 0 1000 -o part0.c     # .pdata groups [0,1000)
python3 -I coverage.py Spider-Man.exe 5000 2
python3 -I test/eh_test.py Spider-Man.exe /tmp/eh seh        # also: cxx, rethrow
python3 -I test/eh_test.py Spider-Man.exe /tmp/eh unwind 400 7   # [fpreg]
python3 -I test/gen_test.py Spider-Man.exe /tmp/t 100 11 25 && \
  clang -O1 -w -I. test/harness.c /tmp/t/lifted.c -lm -no-pie -o /tmp/t/h && /tmp/t/h /tmp/t 60
```

## Design
- **Functions.** The 349,851 `.pdata` entries become 228,686 functions. Entries
  chained with `UNW_FLAG_CHAININFO` (cold parts the compiler split out) are merged
  into their root and lifted as one C function with several address ranges.
  Leaf functions have no `.pdata` on x64, so every direct call or tail-jump target
  in an executable section is also a function. Its extent is bounded by the next
  `.pdata` start, and decoding is recursive descent from the entry.
- **Registers.** Each function `void f_<VA>(CPU *c)` keeps the 16 GPRs in locals
  and spills them to `c->r[]` around calls. XMM registers live in `c->xmm[]`.
  Flags are computed eagerly into a local `Flags f`. The C compiler deletes the
  ones nobody reads, which makes them effectively lazy, as in the 32-bit lifter.
- **Calls.** A direct call pushes the real return address on the guest stack and
  calls `f_<target>` directly. The callee's `ret` pops it. Indirect calls,
  imports (through the IAT) and unknown targets go through `rt_call(c, target)`.
  A `jmp` to another function is a tail call.
- **Switches.** MSVC jump tables are recovered: `lea rB,[__ImageBase]`, an
  optional byte index table, then `mov rT,[rB+idx*4+TABLE]; add rT,rB; jmp rT`.
  The table is bounded by the preceding `cmp idx, N`, and its entries become a
  C `switch` over local labels.
- **Segments.** `gs:` adds `c->gs_base`, the TEB. The TEB is at `gs:[0x30]` and
  TLS slots at `gs:[0x58]`; the runtime fills both. `rdtsc` and `cpuid` call the
  runtime. `cpuid` must report no AVX. `xgetbv` returns XCR0=3 (x87+SSE only), so
  the game's CPU-dispatched AVX paths are never taken.
- **Supported instructions.** Integer, `lock` read-modify-write, string ops,
  `cmpxchg16b`, SSE through SSE4.1, SSSE3 `pshufb`/`palignr`, VEX-encoded 128-bit
  forms (3-operand ones go through a temporary), and FMA (132/213/231, the nm and
  sub variants).

## Exceptions
The game's own exception code stays lifted and runs unchanged:
`_CxxThrowException`, `__CxxFrameHandler4` (17,015 functions use it, almost all
only for destructors), `__CxxFrameHandler3` (194), `__C_specific_handler` (139),
the `__GSHandlerCheck` variants, and the catch, filter and `__finally` funclets.
`rt/eh.c` is what Windows supplies underneath them.
- **Imports.** `RaiseException`, `RtlUnwindEx`, `RtlUnwind`,
  `RtlVirtualUnwind`, `RtlLookupFunctionEntry`, `RtlCaptureContext`,
  `RtlRestoreContext`, `RtlPcToFileHeader` and `RtlCaptureStackBackTrace`. They
  walk the guest stack with the image's own `.pdata`/`UNWIND_INFO`, following
  Windows' x64 rules (Wine's implementation is the reference), including
  chained unwind info, epilogs, machine frames and STATUS_UNWIND_CONSOLIDATE.
  Every structure guest code sees lives on the guest stack.
- **Handlers run as guest code.** Handlers (and the consolidate callback that
  runs a catch block) are called through `rt_call` below the current guest
  frame. Their return address is a sentinel (`EH_SENTINEL_*`) that the unwinder
  recognises:
  - Past a handler call, the walk continues at the context where the exception
    was raised, as Windows' walk through `RtlpExecuteHandlerForException` and
    `RaiseException` does.
  - Past the consolidate callback, it continues at the target frame (Windows'
    `RcConsolidateFrames`), so a `throw;` inside a catch block dispatches
    correctly.
- **Resuming mid-function.** `ehinfo.py` finds every place execution can resume:
  - 47 SEH `__except` targets.
  - 18 C++ catch continuations.
  - The other 108 catch blocks all rethrow, so they have no continuation.

  That is 59 targets in 58 functions (`ehinfo.py` prints them). Only those
  functions get an exception anchor (`x64.h` `EHAnchor`):
  - On entry, the function links the anchor into `CPU.eh_head` and takes a
    `_setjmp`. Every exit unlinks it first (a tail call unlinks before
    the call).
  - To resume at a CONTEXT, the runtime picks the innermost anchor whose entry
    rsp is above the context's rsp; that is the frame that owns it. It loads the
    context into `CPU` and `_longjmp`s there. The function reloads its
    register locals and jumps to the label of `Rip`. Resume points also seed
    discovery, because code after a catch may not be reachable from the
    function's entry.

  Every other function is lifted exactly as before.
- **For the core** (details in `rt/eh.h`):
  - Call `eh_register_image(base, size)` for each mapped PE image.
  - Register `eh_shims` with `W64_FLOAT_ARGS`: the functions take `CPU *` and
    leave their result in `rax`, and the core pops the return address as usual.
  - Fill the TEB's StackBase/StackLimit.
  - Zero-initialize `CPU` (`eh_head` = no anchor).
  - Optionally set `eh_set_unhandled_hook` (UnhandledExceptionFilter, VEH) and
    `eh_set_log` (rt64_log).
  - An unhandled exception is logged, with the C++ type name for `throw`, and
    then goes to `rt_trap`.
- **Tests** (`test/eh_test.py`, real exe code, lifted, on this host).
  - `seh`: the game's thread-naming function raises 0x406D1388 inside
    `__try`/`__except`. It must resume at its `__except` label and return with
    rsp and the callee-saved registers intact. **Passes.**
  - `cxx`: `try { return f(); } catch (...) { return 0; }` (0x14363794C), with
    `f` throwing `std::bad_alloc` through the real `_CxxThrowException`. The
    run goes through FH4, RtlUnwindEx with consolidate, `__CxxCallCatchBlock`
    and the catch funclet, runs the object's destructor, resumes at the
    continuation, and the function returns 0. **Passes.**
  - `rethrow`: the same outer catch, with `f` running a container resize whose
    try block throws. The resize's `catch (...)` frees its buffer and rethrows
    from inside the catch funclet. The nested dispatch walks out through the
    consolidate frame, resumes at `__CxxCallCatchBlock`'s own `__except` (its
    rethrow filter) and then at the outer catch, which returns 0. **Passes.**
  - `unwind`: RtlVirtualUnwind against real frames. Each function runs lifted
    until its first callee, unwinds from there, and the result is compared
    with the state at entry: return address, rsp, rbx/rbp/rsi/rdi/r12-r15.
    - Seed 7: 392 of 400 functions pass.
    - Seed 3: 781 of 800 pass.
    - Frame-register functions only: 71 of 75 pass.
    - 0 mismatches; the rest never reached a call with random inputs.
  - The native-vs-lifted differential test still agrees: 41 pass, 0 mismatches.
- **Not covered.**
  - Collided unwinds: an exception escaping a `__finally` during an unwind;
    such frames are never generated here.
  - Exceptions crossing a host shim frame (a guest callback called from a
    shim, throwing out of it). The longjmp skips the shim's host frame, so a
    shim that holds a host lock around a guest callback must not let an
    exception escape.

## Memory model: identity mapping
A guest pointer is a host pointer, so loads and stores in the generated code are
plain C dereferences with no translation base.
- The image is mapped at its preferred base, 0x140000000, with
  `mmap(MAP_FIXED_NOREPLACE)` at startup before anything else can take the range.
  If it is ever taken, the image can be loaded elsewhere instead: the `.reloc`
  section (2.1 MB) has every absolute address to patch.
- **Android arm64.** User address space is 39-bit (512 GB) on most kernels and
  48-bit on some, and 0x140000000 (5 GB) is valid under both. Android puts
  libraries and the heap high (0x7xxxxxxxxx), so the low range is normally free.
  All guest code is lifted C, so the image only needs read/write mapping, never
  exec. That also makes 16 KB-page devices fine with the PE's 4 KB section layout.
- **Guest heap, stacks and TEB** must come from the runtime's own
  `mmap`-backed arenas, not host `malloc`. On Android 11+, Scudo can return
  pointers carrying a top-byte tag (TBI/MTE). Game code (Havok and the engine)
  may pack bits into pointers or compare them, and expects canonical untagged
  addresses below 2^47. `mmap` memory is untagged.

## Results (Spider-Man.exe, SHA-1 ce47681b…)
**Coverage.** I lifted a random sample of 5,000 functions (255,144 instructions,
seed 2):
- 99.990% of instructions are supported.
- 99.98% of functions lift with no unsupported instruction.
- The remainder is about 25 AVX-256 (ymm) instructions. Those sit in
  CPU-dispatched AVX paths that are not taken when cpuid reports no AVX; they
  are lifted as traps.
- With seed 1: 99.997%.
- In the 5,000 functions, 29 jump tables were recovered. There were 139 indirect
  `jmp`s without a table. All but a handful are virtual tail calls
  (`jmp [rax+N]`), which is correct as `rt_call`.

**Compile.** The C for all 5,000 functions (37 MB, 144 bytes per instruction)
compiles cleanly with `clang -O1` in 64 s of CPU time on this host.

**Differential test.** Each function ran natively from the original bytes and as
lifted C, from the same registers and memory, in forked children. The test
compared all 16 GPRs, all 16 XMM registers and four 64 KB scratch buffers.
- Run 1: 60 leaf functions, 100 random inputs each. 52 pass with 3,561 runs
  bit-identical and 0 mismatches. 8 fault natively on every random input; the
  lifted code faults on the same inputs.
- Run 2: 100 larger functions (25–400 instructions, 9,490 total, 3,374 XMM
  uses), 60 inputs each. 71 pass with 1,480 runs bit-identical and 0 register
  or memory mismatches. 28 fault natively on every input.
- One function differs only in fault behaviour. Natively it takes a #GP on a
  misaligned `movaps` reached through a random pointer, while the lifted code
  tolerates misalignment. That only matters for a program that would already
  crash.

## Known gaps
- **Hardware exceptions.** A fault in lifted code (null pointer, divide by
  zero) is a host signal, not a guest exception: the registers live in C locals,
  so a precise guest CONTEXT cannot be built. No `__except` filter in the exe
  tests for access violations, so nothing relies on it for now.
- **Mid-function indirect targets.** `rt_call` into the middle of a function is
  not handled, except for exception resume points (anchors). The exe links no
  `longjmp` (STATUS_LONGJUMP appears only inside the C++ frame handler);
  `restore_context` handles the jump buffer anyway, but a target would need an
  anchor.
- **Instruction gaps.** AVX-256 (ymm) and x87 are unsupported. Rounding-mode
  changes made through `ldmxcsr` only reach `round*` with imm bit 2; the other
  conversions use host nearest rounding.
- **Weak memory order.** arm64 is weakly ordered and x86 is TSO. `lock` ops and
  `mfence` are sequentially consistent, but ordinary loads and stores are not.
  Lock-free engine code may need the 32-bit port's TSO load/store treatment
  (`TL`/`TS`) on shared accesses.
- **Output size.** The SPILL/LOAD blocks around calls are most of the C size.
  Macros, or spilling only the registers that are live, would shrink it a lot.

## Full-binary estimate
- About 228,700 `.pdata` functions plus about 30–60k leaf functions, at about 51
  instructions each: roughly 12 million instructions.
- At 144 bytes of C per instruction: about 1.7 GB of C. Splitting into about
  1,000 files keeps each compile small.
- Lifting at about 2.75 ms per function: about 11 minutes on one core.
- Compiling at the measured rate (255k instructions in 64 CPU-seconds at -O1):
  about 50 CPU-minutes, so about 25–30 minutes on this 2-core machine. An arm64
  cross-compile should be similar. -O2 roughly doubles it.
