# V3 kernel execution and shared-state audit

The execution model is **parallel guest execution + serial kernel dispatch within commit windows**. Each guest processor has a persistent host lane. A deferred commit begins only after the coordinator has collected every request; an Immediate SVC runs on its single admitted lane. This document distinguishes scheduling ownership from locks. Neither model by itself proves absence of races.

## 3.5: execution phases and ownership

Scope: current desktop runtime and its synchronous/asynchronous callbacks. Public methods are not a blanket promise that arbitrary new host threads can operate the scheduler concurrently. Newly discovered external call chains must be audited against the same thread/window/lock rules.

Locations below refer to the audited worktree, rather than the approximate line numbers in NEW_TASK_V3. `emulator_session.cpp` means `src/runtime/emulator_session.cpp`; other paths are repository-relative.

| Path / verified location | Access thread | Commit window | Shared state and protection |
| --- | --- | --- | --- |
| Parallel admission, `emulator_session.cpp:4258`, shortest budget at `:4271`, memory policy at `:4296`, mode at `:4300` | Scheduler main thread | Before guest execution | More than one prepared slice and no policy serialization selects Deferred. Memory parallelism is independent of kernel dispatch permission. |
| Dynarmic `src/foundation/cpu.cpp:1572`; independent executor `src/foundation/cpu_independent_executor.cpp:252` | Guest lane | Parallel guest phase: no | Deferred records the SVC and halts; neither invokes the kernel handler. Immediate calls the attached handler on the lane. |
| Coordinator `src/foundation/guest_execution_coordinator.cpp:145`, `:186`, worker `:255` | Main submits/collects; one worker per slot | Parallel execution, then barrier | `outstanding` and channel state are protected by coordinator mutex/CVs. `run` cannot return until outstanding is zero. A worker marks Completed and waits for the next Submitted request; it does not continue guest execution during the main commit. |
| `emulator_session.cpp:4328`, `:4356`, `:4429`, `:4435` | Scheduler main thread | Deferred commit after all lanes return | File-fault wait registration (`src/kernel/bsd/vm/mapping.cpp:20`) and each deferred dispatch run here. Both acquire ProcessTableBoundary before the per-kernel mutex. The early TB-clock fast trap only reads the clock and does not enter the audited containers. No new batch is submitted during this loop. |
| Nonparallel admission `emulator_session.cpp:4291`, single-request run `:4349`; Dynarmic `cpu.cpp:1581` | One guest lane; main services host-only callback | Immediate SVC on lane | Even with tiered execution enabled, nonparallel requests are passed to `run` one at a time. `suspend_parallel_access` releases the AddressSpace execution lease; **it is not a kernel lock**. ProcessTableBoundary protects the kernel transaction. |
| Precompile submission `emulator_session.cpp:2952`; `src/foundation/jit_tiered_execution.cpp`; `src/foundation/cpu.cpp:1450` | Host compile workers | Can overlap either phase | Compilation reads memory / publishes JIT artifacts with their own synchronization and uses null TaskVmEvents scopes. It does not invoke the SVC handler or access processes, waitq, Mach namespaces, FileGlob, or kqueue. Precompile tasks suppress the direct parallel-memory fast path; they do not create another guest execution lane. |
| `emulator_session.cpp:3030` service_host; `app/control/live_control.cpp:161` poll | Scheduler main thread, while lane executes | Outside lane's Immediate transaction; may overlap it | Only polls presenter events and moves parsed control commands to main-owned pending commands. Guest injection waits until run returns. LiveControl has no dedicated parsing thread. |
| `src/kernel/kernel.cpp:2445` (boundary at `:2457`), `src/kernel/include/kernel/process_table_boundary.hpp:22` | Main deferred commit, single Immediate lane, or explicit external entry | At kernel transaction entry | Debug builds reject a deferred-lane entry before locking. Outermost boundary records current host thread as kernel_commit_owner while holding process_table_mutex; nested entry and dispatch assert that owner. Ownership clears before unlocking. Assertions add no recovery path. |

### Container paths and asynchronous producers

In this table “main between batches” includes initialization, scheduler servicing before admission, and teardown after collection. These are outside the narrower measured post-run commit interval, so they are explicitly distinguished. Functions called from dispatch inherit its ProcessTableBoundary; the retained Mach/device locks protect their separate domain, not the process map.

| Container / path | Access thread | Commit window | Protection and lifetime |
| --- | --- | --- | --- |
| processes: initialization / image / arguments / fork / exec / exit / reap (`src/kernel/kernel.cpp:615`, `:1368`, `:1517`, `:2259`; `src/kernel/bsd/process.cpp:149`; `src/kernel/bsd/signal/child.cpp:11`) | Main between batches, or Immediate lane through dispatch and synchronous lifecycle callbacks | Deferred or Immediate transaction; initialization/teardown outside | Explicit or inherited ProcessTableBoundary covers map reads/writes and dirty snapshot publication. Synchronous cross-task callbacks inherit the outer transaction. |
| processes: BSD identity, credentials, information, policy, signals, diagnostics, Mach task/thread/processor inspection | Main deferred commit / Immediate lane; process diagnostics also main between batches | Both dispatch forms; diagnostic calls outside | Dispatch or the public diagnostic entry owns ProcessTableBoundary. Mach namespace locks only protect namespace entries; they do not protect ProcessRecord. |
| processes: graphics HLE / IOKit / notify provider query (`kernel.cpp:662`) | Main deferred dispatch / Immediate lane / main graphics completion servicing | Both dispatch forms, or main event service outside measured commit | HLE dispatch, IOKit dispatch, and service_pending_events inherit/acquire ProcessTableBoundary. Detailed retained-lock locations are recorded in §3.1. Notify provider query runs during HLE initialize, not asynchronous publish. |
| processes: orientation resolver (`kernel.cpp:393`) | Presenting main / Immediate lane; callers without boundary can also query from rendering | Inside or outside | Uses live processes only if current thread already owns boundary. Otherwise acquire-loads immutable process_display_snapshot. DisplayState and scene coordinator have their own locks. |
| processes: system buttons / receiver lookup (`kernel.cpp:781`, `:800`) | Current desktop caller: scheduler main (`emulator_session.cpp:2989`, input handling after run). Public API can be called externally | Main between batches; external call may overlap commit | Entries acquire ProcessTableBoundary before mach_mutex. A future external caller therefore waits for the table transaction. Current desktop input handling is not a separate control thread. |
| processes: ringer ABI lookup (`src/kernel/mach/input/graphics_services.cpp:1692`) | Current desktop caller: main control-command switch; API permits external caller | Between batches; external call may overlap commit | Added local ProcessTableBoundary **before** mach_mutex because system_graphics_input_abi_locked reads processes. Notify publish invokes registered dispatchers outside the bus mutex; dispatcher at kernel.cpp:683 independently acquires the table boundary. |
| processes: foreground content / submission (`src/kernel/include/kernel/kernel.hpp:464`, `:472`) | Main stability observer; synchronous presenter callback on main or Immediate lane | Submission inherits transaction; observer between batches | Acquires/reenters ProcessTableBoundary, samples DisplayState before mach_mutex, then checks process identity under both table/Mach domains. |
| Foreground snapshot / input-complete / stable (`kernel.hpp:456`, `:484`, `:489`) | Main transition diagnostics / input handling | Between batches, or inherited presentation flow | mach_mutex protects foreground fields. These paths do not access processes; no table lock added. |
| Touch enqueue (`src/kernel/hid_event_system_hle.cpp:199`, enqueue_touch) | Current desktop caller: main; API permits external caller | Between batches; external enqueue may overlap commit | mach_mutex protects input diagnostic/foreground fields. It does not read the process map. next_process_incarnation watermark is now an atomic relaxed sample because allocation is table-protected but touch intentionally does not take that boundary. Immutable identity is validated when later consumed. |
| waitq: assert/clear/notify, child, ulock, psynch, signal, Mach and multiplex completion (`src/kernel/wait.cpp`, `bsd/ulock.cpp`, `bsd/psynch_runtime.cpp`, `bsd/signal/child.cpp`) | Main deferred dispatch / event service; Immediate lane / host continuation | Deferred/Immediate transactions; event poll between batches | Dispatch, deliver_pending_event and service_pending_events hold ProcessTableBoundary. Child status explicitly enters it. WaitQueue itself is not a concurrent queue. Host workers publish completion tokens instead of changing WaitRecord. |
| waitq retirement (`src/kernel/wait.cpp:12`; runtime retirement before reaper handoff) | Main between batches | Outside measured post-run commit | Main has collected lanes and removes the runtime from scheduler/index before handoff. retire_waits now explicitly takes ProcessTableBoundary and cancels guest waits before the reaper receives it. Reaper does not execute guest wait completion logic. |
| Mach names (`src/mach/include/mach/mach_namespace.hpp:117`); dispatch / transfer / notifications / task teardown | Main deferred / service / lifecycle, or Immediate lane | Both transactions; initialization/teardown between batches | registry_mutex protects namespace registry; per-space LockedSpace protects entries; namespace precedes port/mqueue when nested. Process joins additionally require table boundary. Notify dispatcher has its own boundary. PortObject fileports retain shared FileGlob ownership. |
| FileTable / FileGlob creation, dup/fork, close/exec, fileport and SCM_RIGHTS (`src/kernel/include/kernel/file_table.hpp`; `kernel_shared_state.hpp:699`) | Main deferred / lifecycle, or Immediate lane | Both transactions | Structural mutation inherits ProcessTableBoundary; per-kernel mutex covers syscall state. Shared pointer ownership handles lifetime, OpenFileOffset has a shared mutex, OpenFileStatusFlags uses atomics. shared_ptr by itself does not protect mutable backend/klist fields. |
| Descriptor I/O prepare / completion (`src/kernel/bsd/filesystem/file_io.cpp:10`, `:200`); AIO | Main commit/service, or Immediate lane | Transactions; event poll between batches | FileGlob metadata is inspected at kernel boundary. Worker receives retained file description, duplicated host descriptor and detached bytes, not a FileTable reference. Cursor and copyout updates occur in service_file_io under boundary; cursor also has its own shared mutex. |
| Host file I/O / pager (`src/foundation/host_file_io.cpp:64`, `host_file_pager.cpp:62`) | Host I/O worker | May overlap guest or commit | Worker owns detached request/read data; release/acquire readiness and completion queues publish results. Wake callback only changes host condition/generation and wakes adapters. It does not access the five audited kernel containers. Vnode cache / writeback protection is separate from FileGlob metadata. |
| kqueue registration/index/timers/links/drain/detach (`src/kernel/bsd/kqueue.cpp:19`, `bsd/kqueue_changes.cpp`; `src/kernel/network.cpp:1979`) | Main deferred/service, or Immediate lane | Both transactions; event poll between batches | Inherited ProcessTableBoundary protects registrations, timer indexes and FileGlob klist. KnoteQueue's mutex protects **only active/posted**, not every field. EVFILT timer/proc/vnode/Mach/socket/pipe producers use their source's subscription protocol. |
| kqueue activator (`src/kernel/include/kernel/knote_queue.hpp:129`) | Synchronous producer on kernel owner; asynchronous source may signal | May overlap commit | Weak State lifetime; State::activate holds its mutex for active/posted and signals mutex-protected IoEventSource. The callback does not read registration/index/timer/FileGlob/process state. Structural detacher runs from descriptor close at kernel boundary, not from activator. |
| Host socket readiness (`src/network/host_socket_events.cpp:149`, `:237`) | Poll worker collects; main or Immediate lane calls commit | Collection may overlap commit; delivery inherits boundary | Worker modifies host resource observation under its mutex and publishes generation. commit copies callbacks under host mutex, releases it, then delivers on kernel owner. Callbacks can activate knotes or post wait completions through their own queues. |
| Guest display vsync (`src/kernel/iokit/display/vsync.cpp`, deliver_due_vsync_locked) | Main service_time_dependent_devices, not a dedicated vsync thread | Between batches, table boundary held | service_time_dependent_devices takes table boundary and mach_mutex; namespace/port queues use their own locks. Virtual vsync notification generation does not run on the renderer. |
| Rendering / GPU completion / presentation (`src/kernel/graphics/mobile_framebuffer_sync.cpp:158`, `:227`; `emulator_session.cpp:1442`) | GPU/renderer publishes host completion; main service or Immediate HLE consumes; presenter callback is synchronous | Publication can overlap; guest completion inside boundary | GPU completion only publishes detached fence/ticket/host wake. HLE guest completion executes under dispatch/event-service boundary. Presenter callback enters foreground-recording boundary after DisplayState releases its mutex; renderer does not traverse processes/waitq/FileTable. |
| Runtime reaper (`src/runtime/runtime_reaper.hpp:83`; `src/runtime/process.hpp:215`) | Reaper worker | May overlap subsequent guest batches | Receives retired runtimes/mappings after guest retirement and wait cancellation. Destructor joins/quiesces own compilation, destroys retained resources; no syscall dispatch or process-table mutation. Final backend/event-source ownership uses its own mutex-protected unsubscribe/cancel mechanisms. |

### Lane-side memory faults and callbacks

`src/foundation/cpu.cpp:2224` / `:2227` records a MemoryFault and halts JIT; it does not dispatch a kernel fault handler. `MemoryExecutionSuspend/Resume` (`:1530`) only manages an AddressSpace lease. `InterpreterFallback` (`:1563`) records an exception and halts. Memory watchpoint callback (`emulator_session.cpp:1653`) logs CPU-local registers and the runtime's immutable PID under watchpoint_mutex; it does not traverse processes.

**Faults can execute on parallel lanes.** AddressSpace permission checks, anonymous/COW detach, metadata radix detach, `ensure_page_locked` (`src/foundation/address_space.cpp:1542`), `fault_file_pages` (`:1626`) and `fault_file_page_locked` (`:1572`) use AddressSpace's metadata/write gate and physical backing locks. FilePageCache::load_page (`src/foundation/memory/file_page_cache.cpp:2396`) locks its cache; GuestPageBacking::materialize (`:1699`) can synchronously pread with backing/vnode writeback/io-state mutexes. COW and task fault accounting uses atomic TaskVmEvents counters, not ProcessRecord mutation. The only FilePageTransform implementation (`src/kernel/bsd/vm/shared_region_slide_v2.cpp:154`) applies an immutable slide recipe and interns bytes through the cache; it does not call kernel dispatch or the five audited containers. The exclusive-write observer installed at cpu.cpp:6184 only clears the exclusive monitor.

The separate `prepare_file_access` path (`src/foundation/address_space_file_fault.cpp:10`) can suspend a FilePageFaultScope; `cpu.cpp:5814` converts that pending ticket into result.file_page_fault. Only **that returned category** is registered for a wait by main commit, or completed by the eligible single-lane GuestHostContinuation with exclusive memory. It is incorrect to generalize it to all faults. Host pager reads and compilers can overlap, but none of the inspected fault callbacks reenters the five kernel containers. This is a bounded source audit, not proof that arbitrary future callbacks are safe.

### Validation and limits

The initial assertion-enabled GCC TSan build ran the same two-core boot for 120 seconds and exited 66 because it reported findings. It executed 17,180 parallel batches / 34,360 slices, reached fork/vfork 55/4, and did not reach the readiness/check-in criterion within that instrumented interval. It emitted 2,364 data-race reports and 1,090 lock-order-inversion reports (16 distinct SUMMARY strings). Raw output and the complete location/count inventory are retained as `../runs/v3-tsan.stdout` and `../runs/v3-tsan-report.json`; the verified-source rerun reported 2,560 data-race and 1,314 lock-order-inversion warnings, exited 66, and again reached fork/vfork 55/4 without the 151-check-in milestone in 120 seconds. It executed 24,876 parallel batches / 49,752 slices with debug phase/owner assertions enabled and no assertion failure. Its complete summary location counts, command, binary/output hashes and measurements are committed in `docs/pseudo-kernel-v3-concurrency.json`. Findings are retained, not suppressed. The small ownership regression also passed nested entry, two contending owners, and intentional deferred-lane entry termination with SIGABRT against the assertion-enabled TSan libraries.

Every initial data-race SUMMARY points into Dynarmic ExclusiveMonitor's reservation index/spare-node operations or CheckAndClear. Its SpinLock itself is generated by Xbyak (`external/dynarmic/src/dynarmic/common/spin_lock_x64.cpp:54`, `:68`), so TSan cannot observe its acquire/release synchronization. These reports therefore require that qualification; they have not been dismissed as proven false positives. Lock-order reports include AddressSpace gate → process boundary during Immediate SVC, versus process boundary → gate during main copyout, and JIT/exclusive-resolver/gate ordering. Current coordinator admission prevents main guest servicing during that lane run, but the reported cycles remain listed; no blanket deadlock-free or race-free claim follows. No warning suppressions or recovery paths were added.

TSan instruments host C++ compiled with `-fsanitize=thread`. **Dynarmic-generated guest JIT code is not instrumented.** Even a successful TSan run cannot validate guest direct memory accesses. The debug deferred-lane / commit-owner assertions and actual parallel batch/slice statistics complement host instrumentation; they do not replace a guest memory-model proof. Startup failure must be reported as failure with its actual diagnostics.

`[kernel-batches]` measures run wall time and each completed lane's return-to-barrier time, plus main post-run commit wall time and the corresponding idle lane-time. Removed budget ticks are counted separately. The per-round fraction histogram covers completed rounds with guest work, from loop admission through display refresh; it excludes tail pacing/waits. `loop-wall-ns` also includes idle rounds and pacing. Main post-run commit is only part of the Amdahl serial portion: Immediate SVCs, event service, lifecycle and scheduling add further serial work. No truncation-to-idle conversion or future speedup is inferred.


Release/IPO final §3.5 artifact `7f54e8ef97e5ff741741f1f40d8dac4551596f5ec478a0a14c7dc8a2e7d173fd` passed all nine groups (including the final rerun of the unchanged kernel regression binaries). Two-core `v3-3.5-lanes` exited 0 after 120 seconds, reached 151 distinct check-in requests in 44.233 seconds, and ended with fork/vfork/spawn 92/4/87 and 174 services. This workload is recorded separately from C1; it is not a baseline performance comparison.

It executed 8,724 parallel batches / 17,448 slices. Post-run commit was 1.329178 s / 117.748227 s main-loop wall time (1.129%); over completed guest-work rounds the weighted fraction was 2.014%, p95 2.9%, maximum 99.6% (0.1 percentage-point bins). Parallel run wall time was 8.052165 s.

| Lane | Returned → batch collection (s) | Post-run commit idle (s) |
| --- | ---: | ---: |
| 0 | 2.661886 | 0.568625 |
| 1 | 2.171470 | 0.568625 |

The 3,208 capped slices removed 13,026,897,391 budget ticks. The table measures actual return-to-barrier and commit waits, including completion/admission skew; it does not attribute all idle time to the shortest-budget cap. Lanes are waiting, not executing guest code, during main commit. Immediate SVC time and other host phases remain outside this narrow post-run fraction; §3.3 adds dispatch/boundary timing before assessing the full serial cost.

## 3.1: retained Mach locks and process access contracts

“HLE owner” in the table means the main thread inside deferred dispatch or the sole Immediate lane. Both enter through CompatibilityKernel::dispatch → userland_hle_.dispatch / IOKit dispatch with ProcessTableBoundary already held. Graphics completion servicing instead enters through deliver_pending_event or service_pending_events under the same boundary. None of the listed HLE callbacks is invoked directly by a render/vsync worker.

| Verified file:line | Access thread and commit status | Boundary / retained Mach lock | Change or conclusion |
| --- | --- | --- | --- |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:282` display_write_allowed | HLE owner; deferred/main or Immediate/lane transaction | Caller owns table boundary; local mach_mutex guards foreground routing | Comment + ownership assert at `:281`. Process lookup uses table protection; Mach lock remains for routing. |
| `src/kernel/graphics/opengles_hle.cpp:339` display_write_allowed | HLE owner; either transaction | Inherited table boundary, then mach_mutex | Comment + assert at `:338`. |
| `src/kernel/graphics/core_surface_hle.cpp:590` create_buffer publication; `:767` submit | HLE owner; either transaction | Inherited boundary, then mach_mutex | Caller contract at function heads and assert immediately before each Mach guard (`:589`, `:766`). |
| `src/kernel/graphics/mobile_framebuffer_devices.cpp:81` GetDisplaySize | HLE owner; either transaction | Inherited boundary, then mach_mutex | Callback contract + assert `:80` before ProcessRecord access. |
| `src/kernel/iokit/mobile_file_integrity/service.cpp:72` dispatch_connect_method | IOKit dispatch on HLE owner; either transaction | Inherited boundary, then mach_mutex | Function contract + assert `:71`; device connection lookup and process entitlement lookup retain their respective protection. |
| Profile helpers: `mobile_framebuffer_hle.cpp:61`, `opengles_hle.cpp:116`, `core_surface_hle.cpp:93` | HLE owner; either transaction | Inherited table boundary; no lexical Mach guard required for ProcessRecord | Added helper contract/assert as these process reads also occur outside the listed lexical Mach blocks. |
| `src/kernel/graphics/opengles_display_publication.cpp:102` | HLE owner; either transaction | Inherited boundary; preceding display_write_allowed assertion | Rechecked path through `:96`; assertion dominates the later process read, no additional lock. |
| `src/kernel/graphics/core_surface_scanout.cpp:184` | Main between guest batches, including service_pending_events | refresh_display_scanout explicitly holds boundary; event-service caller may already own it | Comment + assert before scanout ProcessRecord lookup. No renderer-side process-map traversal. |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:106`, `:132`, `:152`; `mobile_framebuffer_devices.cpp:44` | HLE owner; either transaction | Caller boundary inherited; local Mach guard for vsync callback/device observations | These additional guards do not themselves traverse processes. Kept for their device domain. |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:354` application_surface_allowed | HLE owner / main composition servicing; boundary inherited from dispatch/service | mach_mutex protects suppressed-publication set, plus an atomic fast check | No process-table traversal here; no extra boundary acquisition added. |
| `src/kernel/bsd/process.cpp:70` release_process_mach_rights | Main lifecycle or HLE owner; outside measured post-run interval or inside dispatch | exit_process / prepare_exec owns boundary before this helper; Mach guard protects device/port teardown | Caller comment + assert `:58`; namespace and mqueue retain their own locks. Scene/presentation work precedes Mach lock. |
| `src/kernel/bsd/process.cpp:168` exit_process | Main lifecycle or HLE owner; either transaction or main between batches | Explicit table boundary at `:149`, then Mach guard | Existing boundary covers zombie identity / job-control publication. |
| `src/kernel/bsd/process.cpp:695` settimeofday | HLE owner; either transaction | dispatch boundary inherited; Mach guard protects calendar notification subscriptions | Rechecked: this block does not read processes. No extra lock added. |
| `src/kernel/bsd/process.cpp:886` pid_suspend/resume | HLE owner; either transaction | dispatch boundary inherited, then Mach guard | dispatch_bsd_process now asserts caller contract at `:224`; target ProcessRecord reads are covered. |
| `src/kernel/kernel.cpp:538`, `:553` frame/semantic callbacks | HLE completion on main or Immediate lane | Caller boundary, DisplayState sample, then Mach guard | Added inherited-boundary assertions. DisplayState reads occur **before** Mach lock; callback is synchronous. |
| `src/kernel/include/kernel/kernel.hpp:456` foreground_transition_snapshot | Main diagnostics/observer; outside guest execution, may also be queried externally | mach_mutex only | Reads foreground snapshot, no processes access. |
| `kernel.hpp:464`, `:472` content/submission recording | Main observer between batches; synchronous presenter on main/Immediate lane | Explicit/reentrant table boundary → DisplayState sample → mach_mutex | Existing order retained. Process identity helper uses boundary, not Mach guard alone. |
| `kernel.hpp:484`, `:489` input complete/stable | Main transition/input handling between batches; externally callable API | mach_mutex only | Rechecked helpers only mutate foreground milestones; no processes access, no boundary added for symmetry. |

The scope-specific order is table → DisplayState → mach_mutex. Code that needs DisplayState while also inspecting device state samples it before taking mach_mutex; no new reverse edge was introduced in these inspected paths. This order statement does not dismiss TSan's separate memory-gate/JIT lock cycles listed in §3.5.

Release/IPO link passed for `145e61846081d60dbf5b406eacd4291cedf8c09f8284b9bf0490b882660fa994`. The four Mach unit binaries, radix test and seven product-linked assertion groups all passed; the seven unchanged regression objects were relinked to this product's libraries. The 120-second two-core `v3-3.1` boot exited 0, reached 151 check-ins in 44.954 s, and ended at fork/vfork/spawn 92/4/87, 174 services. Exact workload and validation records are in `pseudo-kernel-v3-concurrency.json`; this single run is functional evidence, not a performance ratio. The new HLE ownership checks compile out of this Release artifact; their static caller audit is not represented as exhaustive debug path coverage.

## 3.3: caller trace and measured boundary duration

The desktop controller is polled by scheduler main: `app/control/live_control.cpp:161`; `emulator_session.cpp:3030` collects pending commands during a lane run, while `:3071`–`:3105` and `:3118` onward inject input after collection. Receiver lookup is called by the main-owned `note_interactive_host_activity` (`:2989`–`:2993`). Foreground content observation runs on main, and display submission recording (`:1442` and `:1454`) is a synchronous HLE/presenter callback. `refresh_display_scanout` (`src/kernel/kernel.cpp:997`) and guest vsync are main services. There is no separate desktop control/parser thread taking this boundary during the measured boot. An external API caller would take the existing boundary, but that hypothetical caller was not simulated or measured.

Outermost ProcessTableBoundary now records acquisition wait, hold duration (including snapshot publication), and the caller of each maximum under its existing mutex (`src/kernel/include/kernel/process_table_boundary.hpp:22`). The existing explicit CPU-diagnostics window gates all clock reads; no configuration switch or lock was added. Dispatch records lane versus main duration (`src/kernel/kernel.cpp:2448`). Totals overlap: lane dispatch is inside CPU execution, main dispatch inside post-run commit, and table holds inside both dispatch/event service. They must not be summed as disjoint Amdahl phases. Diagnostics themselves add work.

Release/IPO artifact SHA256 `c61eccd9055a085b531cc0d4957a851cd225ad711f787cdfe646678135c6be2e`, two-core `v3-3.3`, 120 s: exit 0, 151 check-ins at 48.539 s, fork/vfork/spawn **94/4/89**, **172 services**. This workload differs from C1 and is excluded from the final acceptance cohort. Measurement window: approximately 1–119 s; no concurrent build/test/emulator workload.

| Metric | Samples | p95 upper bound | Maximum | Window total |
| --- | ---: | ---: | ---: | ---: |
| Outermost table wait | 18,947,434 | 10 µs | 0.241382 ms | 0.600377 s |
| Outermost table hold | 18,947,434 | 10 µs | 184.305682 ms | 13.219545 s |
| Immediate lane dispatch | 458,825 | 70 µs | 184.306163 ms | 7.733212 s |
| Main deferred dispatch | 8,789 | 160 µs | 4.123693 ms | 0.426843 s |
| Event poll | 6,130,536 | 10 µs | 2.349413 ms | 2.186236 s |
| Event delivery | 57,707 | 50 µs | 6.052532 ms | 0.759597 s |

Percentiles use the existing histogram (10 µs bins below 10 ms); “10 µs” does not imply microsecond precision. Acquisition timing includes uncontended mutex cost, clocks and scheduling delay. It does not establish contention or an external input-response bound. The maximum acquisition was in `service_time_dependent_devices` (`kernel.cpp:2083`), not a control thread.

The maximum hold is dispatch at `kernel.cpp:2457`; the matching stall record is PID 1, BSD #438 shared-region map/slide, 184.303598 ms. That transaction maps guest memory, applies slide transforms, installs HLE images and publishes process ABI fields (`shared_region.cpp:918` onward; `kernel.cpp:1216`, `:1252`, `:1270`). The per-source perf table can evict early startup phase entries, so the final summary does not establish which subphase accounts for this maximum. There is no measured long external-control-thread wait, and event poll is not the long holder. The transaction is retained: dropping/reacquiring its outer table lock while still holding the per-kernel mutex would reverse table → kernel lock order, and simply deleting its boundary would expose process ABI publication. A safe split would need a separately validated preparation/commit design; no speculative lock surgery or new lock was added.

This run executed 8,782 parallel batches / 17,564 slices. Main post-run commit was 1.295181 s / 117.744509 s loop wall (1.100%); completed-work-round fraction p95 2.5%, maximum 99.3%. Lane 0/1 return-to-barrier waits were 3.003292 / 2.378559 s, and each waited 0.561805 s during parallel-batch commit. The separately reported 2,936 capped slices removed 11,843,790,450 budget ticks; those are not measured idle time. All nine regression groups passed after recompiling the seven product-linked assertion groups against this artifact. Full evidence and limitations are in `pseudo-kernel-v3-concurrency.json`.

# Historical V2 location inventory

## 3.2 表访问边界

旧行号基于 `6a7b0a8`，新行号基于本项提交前源码。`表边界` 指 `ProcessTableBoundary` 持 `process_table_mutex`；同步回调共享最外层事务。waitq 不单独加锁。

| 文件:旧行 → 新行 | 旧锁 | 新锁 | 作用/理由 |
| --- | --- | --- | --- |
| `src/kernel/bsd/network/nexus_control.cpp:46 → 46` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto& entitlements =`。 |
| `src/kernel/bsd/network/nexus_options.cpp:71 → 71` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto process = shared_state_->processes.find(binding.process);`。 |
| `src/kernel/bsd/network/process_sockets.cpp:29 → 29` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(target_pid);`。 |
| `src/kernel/bsd/process.cpp:320 → 321` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto result = kernel_bsd::ProcessGroups::query(*shared_state_,`。 |
| `src/kernel/bsd/process.cpp:338 → 338` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(pid);`。 |
| `src/kernel/bsd/process.cpp:346 → 345` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(pid);`。 |
| `src/kernel/bsd/process.cpp:366 → 364` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `for (const auto& [pid, record] : shared_state_->processes) {`。 |
| `src/kernel/bsd/process.cpp:560 → 557` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `if (const auto record =`。 |
| `src/kernel/bsd/process.cpp:627 → 623` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `usage = shared_state_->processes.at(process_.pid).children_resource_usage;`。 |
| `src/kernel/bsd/process.cpp:711 → 706` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const kernel_bsd::JobControlTransition job_control { *shared_state_ };`。 |
| `src/kernel/bsd/process/diagnostics.cpp:16 → 16` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `std::vector<ProcessSnapshot> snapshots;`。 |
| `src/kernel/bsd/process/fork.cpp:45 → 45` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `shared_state_->processes.at(*child).in_vfork = true;`。 |
| `src/kernel/bsd/process/information.cpp:83 → 83` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = target_pid > 0`。 |
| `src/kernel/bsd/process/information.cpp:173 → 172` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(`。 |
| `src/kernel/bsd/process/information.cpp:233 → 231` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(`。 |
| `src/kernel/bsd/process/information.cpp:294 → 291` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = target_pid > 0`。 |
| `src/kernel/bsd/process/memorystatus.cpp:76 → 76` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(pid);`。 |
| `src/kernel/bsd/process/memorystatus.cpp:97 → 96` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `for (const auto& [entry_pid, record] : shared_state_->processes) {`。 |
| `src/kernel/bsd/process/policy.cpp:42 → 42` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(resolved_pid);`。 |
| `src/kernel/bsd/process/resource_monitor.cpp:35 → 35` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = state.processes.find(argument1);`。 |
| `src/kernel/bsd/process/resource_monitor.cpp:53 → 52` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = state.processes.find(pid);`。 |
| `src/kernel/bsd/process/resource_usage.cpp:83 → 83` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `++shared_state_->processes.at(process_.pid).voluntary_context_switches;`。 |
| `src/kernel/bsd/process/resource_usage.cpp:99 → 99` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `usage.set_context_switches(`。 |
| `src/kernel/bsd/process/role.cpp:20 → 20` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(pid);`。 |
| `src/kernel/bsd/process/spawn.cpp:333 → 334` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `auto& record = shared_state_->processes.at(process_.pid);`。 |
| `src/kernel/bsd/process/stackshot.cpp:22 → 22` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto& record = shared_state_->processes.at(pid);`。 |
| `src/kernel/bsd/process/wait.cpp:139 → 140` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `if (const auto result = try_wait_locked(request)) {`。 |
| `src/kernel/bsd/security/code_signing.cpp:39 → 39` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto target = shared_state_->processes.find(target_pid);`。 |
| `src/kernel/bsd/signal/child.cpp:25 → 25` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto record = shared_state_->processes.find(status.pid);`。 |
| `src/kernel/bsd/signal/child.cpp:60 → 58` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `// kern_sig.c: stop wakes the parent channel only while it is running.`。 |
| `src/kernel/bsd/signal/signal.cpp:108 → 108` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto record = shared_state_->processes.find(process_.pid);`。 |
| `src/kernel/bsd/signal/signal.cpp:487 → 487` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto record = shared_state_->processes.find(process_.pid);`。 |
| `src/kernel/graphics/core_surface_hle.cpp:90 → 90` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto process = shared_state->processes.find(process_id);`。 |
| `src/kernel/graphics/core_surface_scanout.cpp:181 → 181` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto process = shared_state_->processes.find(owner_process_id);`。 |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:58 → 58` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto process = shared_state->processes.find(process_id);`。 |
| `src/kernel/graphics/opengles_dispatch_hle.cpp:516 → 516` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `return CodeSignature::has_boolean_entitlement(`。 |
| `src/kernel/graphics/opengles_display_publication.cpp:102 → 102` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto process = shared_state_->processes.find(call.process_id());`。 |
| `src/kernel/graphics/opengles_hle.cpp:113 → 113` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto process = shared_state->processes.find(process_id);`。 |
| `src/kernel/kernel.cpp:391 → 391` | mach_mutex | 表边界（方向 resolver 外部为 snapshot） | 仅进程表/成员/凭证/显示 profile 查询或修改；后继语句 `const auto owner = state->processes.find(owner_process_id);`。 |

新增/替换的边界入口：

- `src/kernel/kernel.cpp:609,776,795,994,1067,1366,1514,1543,1584,2082,2258,2450`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/mach/ipc.cpp:96,270`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/bsd/process.cpp:146`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/bsd/process/diagnostics.cpp:16`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/bsd/process/spawn.cpp:325`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/bsd/signal/signal.cpp:132`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/bsd/signal/child.cpp:11`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/bsd/process/resource_usage.cpp:88`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。
- `src/kernel/include/kernel/kernel.hpp:459,467`：旧为 commit 窗口内 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，约束进入该边界的内核状态访问；具体线程与窗口见上方 V3 审计表。

其余进程表引用的逐点盘点（以下每个行号均在表边界内；原有无 Mach guard 的位置继续无局部锁，混合 guard 不再承担表保护）：

- `src/kernel/bsd/audit_session.cpp:106,107`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/events.cpp:1679,1680,1816,1817`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/network/nexus_control.cpp:47`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/network/nexus_options.cpp:71,72`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/network/process_sockets.cpp:29,30`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/credentials.cpp:101,102,144,145,182,183,210,211,243,244`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/diagnostics.cpp:18,19`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/fork.cpp:45`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/groups.hpp:18,21,31,32,35,39,40,41,58,59,62,72,75`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/information.cpp:51,54,84,85,86,172,174,231,233,292,294,295`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/job_control.hpp:19,31,39,50,53,54`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/memorystatus.cpp:76,77,96`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/persona.cpp:171,172`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/policy.cpp:42,43`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/resource_monitor.cpp:35,36,52,53`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/resource_usage.cpp:83,100`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/role.cpp:20,21`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/spawn.cpp:257,334,422`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/stackshot.cpp:22,175`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/wait.cpp:34,35,95,97,100,101,148,180`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process.cpp:167,168,338,339,345,346,364,558,559,623,883,894,895`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/security/code_signing.cpp:39,40`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/signal/child.cpp:25,26,31,32,36,60`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/signal/signal.cpp:108,109,239,240,398,399,438,456,457,487,488`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/core_surface_hle.cpp:90,91,586,587,760,761`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/core_surface_scanout.cpp:181,182`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/mobile_framebuffer_devices.cpp:81,82`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/mobile_framebuffer_hle.cpp:58,59,277,278`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/opengles_dispatch_hle.cpp:517`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/opengles_display_publication.cpp:102,103`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/opengles_hle.cpp:113,114,334,335`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/include/kernel/kernel_shared_state.hpp:556,557,1953,2105,2106,2117`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；identity/foreground helper；调用方先拥有表边界，再持混合设备 Mach guard。快照发布者拥有表边界。
- `src/kernel/iokit/mobile_file_integrity/service.cpp:91,92`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/kernel.cpp:406,407,615,626,628,630,632,657,659,786,787,1208,1209,1246,1247,1265,1266,1383,1401,1402,1515,2388,2389,2422,2430,2432,2436`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；方向 resolver 在外部只读发布快照，内部读表；其余为已列出的表边界入口或其同步回调。
- `src/kernel/mach/graphics_observer.cpp:70,71`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/input/graphics_services.cpp:147,148,160,161,166,193,194,212,213,249,250,634,635,728,730,1572,1573,1739,1741,1877,1879,1902,1905,1991,1993,2113,2114,2182,2183,2192,2193,2296,2297,2402,2406,2422,2423,2430,2431,2432,2487,2490,2492,2493,2496,2518,2526`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/ipc.cpp:279,280,315,316,340,341`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/notification_message.cpp:85,86`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/context.cpp:27,28`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/guarded_mig.hpp:74,75`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/limits.cpp:28,29`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/membership.cpp:22,23`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/queries.hpp:148,149`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port_message.cpp:109,110`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/processor/processor_set.cpp:200`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/rights_message.cpp:381,382`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/send.cpp:244,245`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/support.cpp:319,320,336,337,345,346,798`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/enumeration.cpp:33,34`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/info.cpp:60,61`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/lifecycle.hpp:56`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/special_ports.hpp:51,52,118,119`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/suspension.hpp:24,25,76,77`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/transport/message_trace.hpp:70,71`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/traps/task.cpp:62,65,105,108,148`：旧为局部 mach_mutex 或既有 commit 窗口内的串行内核 dispatch；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。

保留的混合 guard：process.cpp exit/teardown 保护 process_kevent、sandbox、foreground 与 IPC teardown；information.cpp inspect 保护 task_trace/host port transaction；stackshot.cpp enumeration 读取 Mach thread registry；audit_session/persona/spawn 保护对应 registry/rights；graphics admission/publication guard 保护设备 scene/port 路由。3.1 将继续逐点核对所有保留的 Mach guard。

显示锁序核对：`kernel.cpp` frame-presented handler 的旧 `mach_mutex → presented_frames()` 改为先读取 frame count；semantic handler、submission helper、refresh scanout 均先读 display，再取 Mach 锁或在独立 Mach 作用域后调用 display。全 `src/` 直接 DisplayState 方法调用与 Mach guard 词法作用域无交集；方向 resolver 在边界外不取表锁/Mach 锁。

## 3.1 Mach guard 逐点清单

旧行号基于 `ac70c37`，新行号基于 3.1 提交。namespace 的 `lookup/resolve/copyout/...` 内部取 task space 锁，port table 与 mqueue API 内部取各自锁；嵌套时保持 namespace → port。没有新增锁。thread/identity 注册表由串行内核边界保护，host 调度快照先进入已存在的 ProcessTableBoundary。

XNU 对照：`sys_ulock.c::ulock_resolve_owner` 通过当前 task 的 thread capability 解析 owner；`ipc_object.c::ipc_object_translate` 先锁 space、再锁 object、释放 space，不存在全局 IPC 事务锁。

| 文件:旧行 → 新行 | 旧锁 → 新锁/无局部锁 | 理由 |
| --- | --- | --- |
| `src/kernel/bsd/audit_session.cpp:74 → 74` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | audit registry lifetime is serial task identity; namespace and port methods lock internally |
| `src/kernel/bsd/fileport.cpp:52 → 52` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | fileport rights use namespace/port methods; transfer registry lifetime is serial kernel data (object payload follows in 3.4) |
| `src/kernel/bsd/fileport.cpp:82 → 81` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | fileport rights use namespace/port methods; transfer registry lifetime is serial kernel data (object payload follows in 3.4) |
| `src/kernel/bsd/kevent_sources.cpp:17 → 17` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | process event generations are serial kernel data |
| `src/kernel/bsd/kqueue_changes.cpp:171 → 171` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | process event generations/subscriptions are serial kernel data |
| `src/kernel/bsd/process/information.cpp:50 → 50` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | task trace memory/host special-port IPC transaction; serial lifetime, per-port queue locks |
| `src/kernel/bsd/process/persona.cpp:26 → 26` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | persona registry and process credentials belong to the serial process boundary |
| `src/kernel/bsd/process/persona.cpp:70 → 69` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | persona registry and process credentials belong to the serial process boundary |
| `src/kernel/bsd/process/spawn.cpp:78 → 78` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | watchport references/importance and task special ports; serial lifetime, namespace/port operations lock internally |
| `src/kernel/bsd/process/spawn.cpp:232 → 232` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | watchport references/importance and task special ports; serial lifetime, namespace/port operations lock internally |
| `src/kernel/bsd/process/spawn.cpp:256 → 255` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | watchport references/importance and task special ports; serial lifetime, namespace/port operations lock internally |
| `src/kernel/bsd/process/spawn.cpp:275 → 273` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | watchport references/importance and task special ports; serial lifetime, namespace/port operations lock internally |
| `src/kernel/bsd/process/stackshot.cpp:174 → 174` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | thread identity enumeration under process boundary |
| `src/kernel/bsd/psynch.cpp:219 → 219` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | psynch owner/target identity at serial dispatch; capability lookup uses namespace lock |
| `src/kernel/bsd/psynch.cpp:270 → 269` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | psynch owner/target identity at serial dispatch; capability lookup uses namespace lock |
| `src/kernel/bsd/pthread_qos_policy.cpp:104 → 104` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | pthread target Send capability; namespace lookup plus serial identity registry |
| `src/kernel/bsd/pthread_runtime.cpp:930 → 930` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | QoS override target Send capability; namespace lookup plus serial identity registry |
| `src/kernel/bsd/security/mac.cpp:43 → 43` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | sandbox extension registry accessed only by serial syscall/fork/exit |
| `src/kernel/bsd/signal/signal.cpp:358 → 358` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | pthread_kill target Send capability; namespace lookup plus serial identity registry |
| `src/kernel/bsd/ulock.cpp:155 → 155` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | unfair owner / wake-thread capability lookup; lookup locks the namespace internally, thread identity lifetime is serialized |
| `src/kernel/bsd/ulock.cpp:209 → 208` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | unfair owner / wake-thread capability lookup; lookup locks the namespace internally, thread identity lifetime is serialized |
| `src/kernel/iokit.cpp:1125 → 1125` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | initial task-local remote-name resolution only; namespace lookup locks internally |
| `src/kernel/kernel.cpp:656 → 656` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | launchd process-image query under process boundary |
| `src/kernel/kernel.cpp:678 → 677` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | notify dispatcher enters process boundary; namespace lookup and mqueue enqueue lock internally |
| `src/kernel/kernel.cpp:1106 → 1105` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | exec trace-memory and thread identity retirement under process boundary |
| `src/kernel/kernel.cpp:1145 → 1143` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | cancel Mach wait registrations; no device state |
| `src/kernel/kernel.cpp:1206 → 1203` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | per-process UIKit input ABI publication under process boundary |
| `src/kernel/kernel.cpp:1244 → 1240` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | per-process GraphicsServices ABI publication under process boundary |
| `src/kernel/kernel.cpp:1263 → 1258` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | per-process CoreAnimation ABI publication under process boundary |
| `src/kernel/kernel.cpp:1500 → 1494` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | exec generation/knote activation under process boundary |
| `src/kernel/kernel.cpp:1874 → 1867` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | kevent diagnostic capability/queue probes with namespace/mqueue locks |
| `src/kernel/kernel.cpp:1915 → 1907` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | receive diagnostic capability/port-set probe under ProcessTableBoundary |
| `src/kernel/kernel.cpp:2227 → 2218` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | thread identity query explicitly enters process boundary |
| `src/kernel/kernel.cpp:2377 → 2368` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | fork task identity inheritance under process boundary; namespace/port methods lock internally |
| `src/kernel/mach/traps/scheduler.cpp:34 → 34` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | thread-switch target capability lookup; namespace lock and transaction-protected identity lifetime |
| `src/kernel/multiplex_waits.cpp:101 → 101` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | process subscriptions and Mach namespace/mqueue event sources; ProcessTableBoundary, no waitq lock |
| `src/kernel/multiplex_waits.cpp:107 → 106` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | process subscriptions and Mach namespace/mqueue event sources; ProcessTableBoundary, no waitq lock |
| `src/kernel/network.cpp:1542 → 1542` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | Mach kevent capability/ready queue probe; namespace then independent mqueue transaction |
| `src/kernel/wait.cpp:103 → 103` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | cancel only Mach wait registrations; ProcessTableBoundary plus existing send/receive queue transaction |
| `src/kernel/wait.cpp:107 → 106` | mach_mutex → namespace/mqueue API + ProcessTableBoundary | cancel only Mach wait registrations; ProcessTableBoundary plus existing send/receive queue transaction |

保留点（每个 guard 单列；Mach 只保护下列设备/调度数据，进程表保护仍由表边界承担）：

| 文件:旧行 → 新行 | 旧锁 → 新锁 | 理由；作用域中的具体成员 |
| --- | --- | --- |
| `src/kernel/bsd/apple80211.cpp:51 → 51` | mach_mutex → mach_mutex | shared virtual Wi-Fi device availability; `wifi_service_available` |
| `src/kernel/bsd/posix_semaphore.cpp:68 → 68` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `posix_named_semaphore_objects` |
| `src/kernel/bsd/posix_semaphore.cpp:119 → 119` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `posix_named_semaphore_objects` |
| `src/kernel/bsd/posix_semaphore.cpp:157 → 157` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `` |
| `src/kernel/bsd/posix_semaphore.cpp:174 → 174` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `` |
| `src/kernel/bsd/process/spawn.cpp:408 → 405` | mach_mutex → mach_mutex | foreground device transition diagnostic snapshot; `foreground_application_attempt_process_id, pending_application_launch_touch_sequence, processes, pending_application_launch_incarnation_boundary` |
| `src/kernel/bsd/process.cpp:67 → 67` | mach_mutex → mach_mutex | device lifecycle: graphics/foreground routing teardown with task IPC retirement; `cancel_mach_sends_locked, cancel_mach_receives_locked, mach_namespaces, mach_registered_ports` |
| `src/kernel/bsd/process.cpp:165 → 165` | mach_mutex → mach_mutex | foreground transition cancellation, combined with exit publication within the commit boundary; `processes, sandbox_extensions, process_kevent_states, mark_foreground_transition_cancelled_for_process_locked` |
| `src/kernel/bsd/process.cpp:690 → 690` | mach_mutex → mach_mutex | clock/calendar notification scheduler state; `darwin_version` |
| `src/kernel/bsd/process.cpp:881 → 881` | mach_mutex → mach_mutex | task scheduler suspension holds and runtime runnable state; `processes` |
| `src/kernel/bsd/pthread_runtime.cpp:590 → 590` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `cancel_mach_sends_locked, task_thread_port_objects, mach_namespaces, update` |
| `src/kernel/graphics/core_surface_hle.cpp:584 → 584` | mach_mutex → mach_mutex | graphics/HID device state and publication; `processes, application_fullscreen_surface_publications, suppress_future_application_fullscreen_surface_processes, suppressed_application_fullscreen_surface_publications, application_fullscreen_surface_suppression_active` |
| `src/kernel/graphics/core_surface_hle.cpp:759 → 759` | mach_mutex → mach_mutex | graphics/HID device state and publication; `processes` |
| `src/kernel/graphics/mbx2d_hle.cpp:618 → 618` | mach_mutex → mach_mutex | graphics/HID device state and publication; `suppressed_application_fullscreen_surface_publications` |
| `src/kernel/graphics/mobile_framebuffer_devices.cpp:42 → 42` | mach_mutex → mach_mutex | graphics/HID device state and publication; `mach_namespaces, external_framebuffer_service` |
| `src/kernel/graphics/mobile_framebuffer_devices.cpp:77 → 77` | mach_mutex → mach_mutex | graphics/HID device state and publication; `external_framebuffer, processes` |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:102 → 102` | mach_mutex → mach_mutex | graphics/HID device state and publication; `observe_display_vsync_callback_locked` |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:128 → 128` | mach_mutex → mach_mutex | graphics/HID device state and publication; `observe_display_vsync_frame_begin_locked` |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:148 → 148` | mach_mutex → mach_mutex | graphics/HID device state and publication; `observe_display_vsync_swap_end_locked` |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:276 → 276` | mach_mutex → mach_mutex | graphics/HID device state and publication; `processes` |
| `src/kernel/graphics/mobile_framebuffer_hle.cpp:348 → 348` | mach_mutex → mach_mutex | graphics/HID device state and publication; `suppressed_application_fullscreen_surface_publications` |
| `src/kernel/graphics/opengles_hle.cpp:333 → 333` | mach_mutex → mach_mutex | graphics/HID device state and publication; `processes` |
| `src/kernel/hid_event_system_hle.cpp:207 → 207` | mach_mutex → mach_mutex | graphics/HID device state and publication; `allocate_physical_input_sequence_locked, hid_event_queue, clock, pending_application_launch_touch_sequence, pending_application_launch_incarnation_boundary, next_process_incarnation` |
| `src/kernel/hid_event_system_hle.cpp:360 → 360` | mach_mutex → mach_mutex | graphics/HID device state and publication; `multitouch_hid_service` |
| `src/kernel/include/kernel/kernel.hpp:453 → 453` | mach_mutex → mach_mutex | foreground transition device observation and diagnostic state; `foreground_transition_snapshot` |
| `src/kernel/include/kernel/kernel.hpp:460 → 460` | mach_mutex → mach_mutex | foreground transition device observation and diagnostic state; `note_foreground_transition_content_change_locked` |
| `src/kernel/include/kernel/kernel.hpp:471 → 471` | mach_mutex → mach_mutex | foreground transition device observation and diagnostic state; `mark_foreground_transition_locked, note_foreground_transition_content_change_locked` |
| `src/kernel/include/kernel/kernel.hpp:481 → 481` | mach_mutex → mach_mutex | foreground transition device observation and diagnostic state; `mark_foreground_transition_input_complete_locked` |
| `src/kernel/include/kernel/kernel.hpp:486 → 486` | mach_mutex → mach_mutex | foreground transition device observation and diagnostic state; `mark_foreground_transition_stable_locked` |
| `src/kernel/include/kernel/kernel.hpp:498 → 498` | mach_mutex → mach_mutex | foreground transition device observation and diagnostic state; `foreground_application_attempt_process_id` |
| `src/kernel/include/kernel/kernel.hpp:503 → 503` | mach_mutex → mach_mutex | foreground transition device observation and diagnostic state; `foreground_application_attempt_process_id, application_launch_attempts` |
| `src/kernel/iokit/audio/service.cpp:503 → 503` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_namespaces, mach_port_objects, iokit_audio_connections` |
| `src/kernel/iokit/audio/service.cpp:566 → 566` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/audio/service.cpp:594 → 594` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_audio_connections` |
| `src/kernel/iokit/audio/service.cpp:681 → 681` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_audio_connections` |
| `src/kernel/iokit/audio/service.cpp:736 → 736` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_audio_connections, iokit_connections, iokit_services, audio_output_gain` |
| `src/kernel/iokit/audio/service.cpp:958 → 958` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/audio/service.cpp:983 → 983` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_audio_connections` |
| `src/kernel/iokit/baseband/service.cpp:89 → 89` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, iokit_services, clock` |
| `src/kernel/iokit/camera/service.cpp:268 → 268` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/camera/service.cpp:315 → 315` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_namespaces, mach_port_objects, iokit_camera_accelerator_connections` |
| `src/kernel/iokit/camera/service.cpp:344 → 344` | mach_mutex → mach_mutex | device registry/client state and notifications; `camera_sensor_variables, iokit_camera_accelerator_connections, clock, iokit_camera_capture_requests, note_kernel_event_transition, enqueue_mach_message_locked` |
| `src/kernel/iokit/camera/service.cpp:500 → 500` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_camera_capture_requests, iokit_connections, iokit_camera_accelerator_connections, note_kernel_event_transition` |
| `src/kernel/iokit/camera/service.cpp:537 → 537` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_port_objects, enqueue_mach_message_locked` |
| `src/kernel/iokit/display/vsync.cpp:205 → 205` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, external_framebuffer_service, external_framebuffer, display_geometry, iokit_display_vsync, mark_foreground_transition_locked, clock, iokit_display_connections, requested_display_power_state` |
| `src/kernel/iokit/display/vsync.cpp:403 → 403` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/display/vsync.cpp:461 → 461` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_namespaces, mach_port_objects, iokit_display_vsync, iokit_display_vsync_registration_generation` |
| `src/kernel/iokit/graphics/service.cpp:238 → 238` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_graphics_connections` |
| `src/kernel/iokit/graphics/service.cpp:325 → 325` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_graphics_connections` |
| `src/kernel/iokit/graphics/service.cpp:376 → 376` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_namespaces, iokit_graphics_connections` |
| `src/kernel/iokit/graphics/service.cpp:441 → 441` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_graphics_connections, iokit_connections` |
| `src/kernel/iokit/graphics/service.cpp:570 → 570` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/graphics/service.cpp:595 → 595` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_graphics_connections` |
| `src/kernel/iokit/hid/event_queue.cpp:63 → 63` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, iokit_hid_connections, enqueue_mach_message_locked` |
| `src/kernel/iokit/hid/service.cpp:255 → 255` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/hid/service.cpp:287 → 287` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_namespaces, mach_port_objects, iokit_hid_connections` |
| `src/kernel/iokit/hid/service.cpp:350 → 350` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_hid_connections, iokit_connections, iokit_services` |
| `src/kernel/iokit/hid/service.cpp:433 → 433` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_hid_connections` |
| `src/kernel/iokit/hid/service.cpp:520 → 520` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services, iokit_connections, iokit_hid_connections` |
| `src/kernel/iokit/hid/service.cpp:559 → 559` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/hid/service.cpp:584 → 584` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_hid_connections` |
| `src/kernel/iokit/jpeg/service.cpp:121 → 121` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit/keybag/service.cpp:154 → 154` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, iokit_services, system_keybag_handle, next_keybag_handle, key_store` |
| `src/kernel/iokit/keybag/service.cpp:313 → 313` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, iokit_services, effaceable_storage_blob` |
| `src/kernel/iokit/mbx/service.cpp:244 → 244` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, iokit_services` |
| `src/kernel/iokit/mbx/service.cpp:315 → 315` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_mbx_connections` |
| `src/kernel/iokit/mobile_file_integrity/service.cpp:68 → 68` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, iokit_services, processes` |
| `src/kernel/iokit/power.cpp:153 → 153` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_port_objects, iokit_services, allocate_mach_object, iokit_connections` |
| `src/kernel/iokit/power.cpp:275 → 275` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services, allocate_mach_object, mach_port_objects, iokit_interest_notifications` |
| `src/kernel/iokit.cpp:1172 → 1171` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit.cpp:1198 → 1197` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit.cpp:1313 → 1312` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_registry_root_object` |
| `src/kernel/iokit.cpp:1336 → 1335` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services, iokit_registry_root_object` |
| `src/kernel/iokit.cpp:1382 → 1381` | mach_mutex → mach_mutex | device registry/client state and notifications; `allocate_mach_object, mach_port_objects, iokit_iterators` |
| `src/kernel/iokit.cpp:1435 → 1434` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit.cpp:1524 → 1523` | mach_mutex → mach_mutex | device registry/client state and notifications; `allocate_mach_object, mach_port_objects, iokit_iterators, iokit_notifications` |
| `src/kernel/iokit.cpp:1570 → 1569` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_iterators` |
| `src/kernel/iokit.cpp:1595 → 1594` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services` |
| `src/kernel/iokit.cpp:1672 → 1671` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services` |
| `src/kernel/iokit.cpp:1733 → 1732` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services` |
| `src/kernel/iokit.cpp:1762 → 1761` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services` |
| `src/kernel/iokit.cpp:1819 → 1818` | mach_mutex → mach_mutex | device registry/client state and notifications; `allocate_mach_object, mach_port_objects, iokit_iterators, iokit_services` |
| `src/kernel/iokit.cpp:1857 → 1856` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_registry_root_object, iokit_services` |
| `src/kernel/iokit.cpp:1986 → 1985` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_registry_root_object, iokit_services` |
| `src/kernel/iokit.cpp:2091 → 2090` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_connections, iokit_services` |
| `src/kernel/iokit.cpp:2112 → 2111` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services, nvram_serialized` |
| `src/kernel/iokit.cpp:2192 → 2191` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services` |
| `src/kernel/iokit.cpp:2282 → 2281` | mach_mutex → mach_mutex | device registry/client state and notifications; `task_port_pids, iokit_services, allocate_mach_object, mach_port_objects, iokit_connections` |
| `src/kernel/iokit.cpp:2341 → 2340` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_services, allocate_mach_object, mach_port_objects, iokit_connections` |
| `src/kernel/iokit.cpp:2407 → 2406` | mach_mutex → mach_mutex | device registry/client state and notifications; `` |
| `src/kernel/iokit.cpp:2586 → 2585` | mach_mutex → mach_mutex | device registry/client state and notifications; `iokit_display_vsync` |
| `src/kernel/iokit.cpp:2642 → 2641` | mach_mutex → mach_mutex | device registry/client state and notifications; `mach_namespaces` |
| `src/kernel/kernel.cpp:93 → 93` | mach_mutex → mach_mutex | bootstrap routing/scheduler retry-generation snapshot; `bootstrap_checked_in_services` |
| `src/kernel/kernel.cpp:518 → 518` | mach_mutex → mach_mutex | surface transport device identity/payload; `` |
| `src/kernel/kernel.cpp:524 → 524` | mach_mutex → mach_mutex | surface transport device identity/payload; `` |
| `src/kernel/kernel.cpp:537 → 537` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `mark_foreground_transition_locked` |
| `src/kernel/kernel.cpp:550 → 550` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `mark_foreground_transition_locked, note_foreground_transition_content_change_locked` |
| `src/kernel/kernel.cpp:593 → 593` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `application_touch_suspended, application_suspension_reason, suspended_application_scene_process_id` |
| `src/kernel/kernel.cpp:648 → 648` | mach_mutex → mach_mutex | bootstrap routing/scheduler retry-generation snapshot; `bootstrap_checked_in_services` |
| `src/kernel/kernel.cpp:757 → 756` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `pending_application_launch_touch_sequence, foreground_application_attempt_process_id` |
| `src/kernel/kernel.cpp:777 → 776` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `bootstrap_service_objects, mach_port_objects, processes` |
| `src/kernel/kernel.cpp:803 → 802` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `pending_application_launch_touch_sequence, requested_display_power_state, foreground_application_owns_home_locked, springboard_unlock_touch_pending, springboard_unlock_touch_active` |
| `src/kernel/kernel.cpp:880 → 879` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `mach_graphics_input_queue_candidates, message_queue, device_mach_messages, mach_port_objects, mach_port_set_links_by_member` |
| `src/kernel/kernel.cpp:967 → 966` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `requested_display_power_state` |
| `src/kernel/kernel.cpp:997 → 996` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `requested_display_power_state` |
| `src/kernel/kernel.cpp:1234 → 1230` | mach_mutex → mach_mutex | graphics/HID/foreground/power device state; `ioaccel_event_abi` |
| `src/kernel/kernel.cpp:1708 → 1701` | mach_mutex → mach_mutex | bootstrap routing/scheduler retry-generation snapshot; `bootstrap_service_generations` |
| `src/kernel/kernel.cpp:1996 → 1987` | mach_mutex → mach_mutex | clock/timer and display/camera scheduling/deadline state; `kernel_event_generation_snapshot, shared_timer_deadline_cache_valid, shared_timer_deadline_cache_generation, mach_timer_deadlines, display_console, panel_backlight, shared_timer_deadline_cache` |
| `src/kernel/kernel.cpp:2034 → 2025` | mach_mutex → mach_mutex | clock/timer and display/camera scheduling/deadline state; `` |
| `src/kernel/kernel.cpp:2045 → 2036` | mach_mutex → mach_mutex | clock/timer and display/camera scheduling/deadline state; `mach_timer_deadlines, mach_timers, enqueue_mach_message_locked, note_kernel_event_transition` |
| `src/kernel/kernel.cpp:2089 → 2080` | mach_mutex → mach_mutex | clock/timer and display/camera scheduling/deadline state; `panel_backlight, note_kernel_event_transition, display_console, display_geometry, user_interface_geometry, requested_display_power_state` |
| `src/kernel/kernel.cpp:2116 → 2107` | mach_mutex → mach_mutex | clock/timer and display/camera scheduling/deadline state; `` |
| `src/kernel/mach/input/graphics_services.cpp:1331 → 1331` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `active_springboard_alert_items` |
| `src/kernel/mach/input/graphics_services.cpp:1357 → 1357` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `springboard_lock_screen_active, clock, iokit_display_vsync, springboard_enqueued_active_touch_begin_sequence, springboard_active_touch_begin_sequence, springboard_unlock_touch_begin_sequence, springboard_unlock_touch_end_sequence, next_graphics_input_sequence, springboard_unlock_touch_start_x, springboard_unlock_touch_start_y` |
| `src/kernel/mach/input/graphics_services.cpp:1647 → 1647` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `allocate_physical_input_sequence_locked, bootstrap_service_objects, hid_event_queue, clock, pending_graphics_system_events` |
| `src/kernel/mach/input/graphics_services.cpp:1681 → 1681` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `springboard_unlock_touch_pending, springboard_unlock_touch_active, springboard_lock_screen_active` |
| `src/kernel/mach/input/graphics_services.cpp:1694 → 1694` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `allocate_physical_input_sequence_locked, bootstrap_service_objects, pending_graphics_system_events` |
| `src/kernel/mach/input/graphics_services.cpp:1828 → 1828` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `` |
| `src/kernel/mach/input/graphics_services.cpp:1864 → 1864` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `application_touch_suspended, application_suspension_reason, suspended_application_scene_process_id, processes` |
| `src/kernel/mach/input/graphics_services.cpp:1890 → 1890` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `foreground_application_attempt_process_id, pending_application_handoff_process_id, processes, pending_application_launch_touch_sequence, pending_application_launch_incarnation_boundary, springboard_pending_launch_touch_sequence` |
| `src/kernel/mach/input/graphics_services.cpp:2143 → 2143` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `` |
| `src/kernel/mach/input/graphics_services.cpp:2150 → 2150` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `application_scene_context_owners` |
| `src/kernel/mach/input/graphics_services.cpp:2165 → 2165` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `application_scene_context_owners, application_suspension_reason, processes, mach_port_objects, pending_application_event_object, foreground_application_attempt_process_id, application_touch_suspended, suspended_application_scene_process_id, active_application_scene, latest_application_scene_transform` |
| `src/kernel/mach/input/graphics_services.cpp:2517 → 2517` | mach_mutex → mach_mutex | graphics input, application/scene device routing and host input; `processes, application_event_objects_by_process, mach_port_objects, latest_application_scene_transform, pending_application_event_object, application_touch_suspended, application_suspension_reason, suspended_application_scene_process_id, active_application_scene, application_scene_transforms` |
| `src/kernel/mach/ipc.cpp:104 → 104` | mach_mutex → mach_mutex | display-vsync scheduling snapshot / graphics receive-copyout observer; `iokit_display_vsync, iokit_display_vsync_deadlines` |
| `src/kernel/mach/ipc.cpp:132 → 133` | mach_mutex → mach_mutex | display-vsync scheduling snapshot / graphics receive-copyout observer; `iokit_display_vsync` |
| `src/kernel/mach/ipc.cpp:150 → 152` | mach_mutex → mach_mutex | display-vsync scheduling snapshot / graphics receive-copyout observer; `iokit_display_vsync` |
| `src/kernel/mach/ipc.cpp:180 → 183` | mach_mutex → mach_mutex | display-vsync scheduling snapshot / graphics receive-copyout observer; `iokit_display_vsync, task_thread_port_objects, message_queue, device_mach_messages` |
| `src/kernel/mach/ipc.cpp:977 → 981` | mach_mutex → mach_mutex | display-vsync scheduling snapshot / graphics receive-copyout observer; `observe_display_vsync_receive_locked, pending_application_launch_touch_sequence, foreground_application_attempt_process_id` |
| `src/kernel/mach/semaphore.cpp:257 → 257` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `mach_semaphores, waitq, clock` |
| `src/kernel/mach/send.cpp:238 → 238` | mach_mutex → mach_mutex | bootstrap/graphics send observer metadata; `` |
| `src/kernel/mach/send.cpp:356 → 356` | mach_mutex → mach_mutex | bootstrap/graphics send observer metadata; `note_mach_graphics_message_locked` |
| `src/kernel/mach/transport/message_trace.hpp:23 → 23` | mach_mutex → mach_mutex | foreground device transition diagnostic snapshot; `foreground_application_attempt_process_id` |
| `src/kernel/mach/transport/message_trace.hpp:35 → 35` | mach_mutex → mach_mutex | foreground device transition diagnostic snapshot; `foreground_application_attempt_process_id, mach_port_objects, processes` |
| `src/kernel/mach/traps/semaphore.cpp:25 → 25` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `` |
| `src/kernel/mach/traps/semaphore.cpp:35 → 35` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `` |
| `src/kernel/mach/traps/semaphore.cpp:45 → 45` | mach_mutex → mach_mutex | scheduler semaphore count/object lifetime and waiter selection (not waitq alone); `` |
| `src/kernel/mach/traps/timer.cpp:23 → 23` | mach_mutex → mach_mutex | scheduler timer objects/deadline index; `allocate_mach_object, mach_timers, mach_port_objects, mach_namespaces` |
| `src/kernel/mach/traps/timer.cpp:45 → 45` | mach_mutex → mach_mutex | scheduler timer objects/deadline index; `mach_timers, mach_timer_deadlines, note_kernel_event_transition` |
| `src/kernel/mach/traps/timer.cpp:71 → 71` | mach_mutex → mach_mutex | scheduler timer objects/deadline index; `mach_timers, mach_timer_deadlines, note_kernel_event_transition` |
| `src/kernel/mach/traps/timer.cpp:97 → 97` | mach_mutex → mach_mutex | scheduler timer objects/deadline index; `mach_timers, mach_timer_deadlines, note_kernel_event_transition` |
| `src/kernel/network.cpp:129 → 129` | mach_mutex → mach_mutex | shared virtual Wi-Fi device availability; `wifi_service_available` |

`wait.cpp` Mach send/receive cancel 和 `multiplex_waits.cpp` source subscriptions 的 waitq-only guards 已删除。semaphore guards 同时保护 count/object/selection，clock guards 保护 deadline，不能归为 waitq-only。`kernel.cpp::wait_on_timer` 的 guard 仅覆盖 bootstrap generation 的快照，assert_wait 在其外。
