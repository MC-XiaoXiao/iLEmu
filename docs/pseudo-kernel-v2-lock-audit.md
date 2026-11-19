# V2 进程表与 Mach 锁清单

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

- `src/kernel/kernel.cpp:609,776,795,994,1067,1366,1514,1543,1584,2082,2258,2450`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/mach/ipc.cpp:96,270`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/bsd/process.cpp:146`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/bsd/process/diagnostics.cpp:16`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/bsd/process/spawn.cpp:325`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/bsd/signal/signal.cpp:132`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/bsd/signal/child.cpp:11`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/bsd/process/resource_usage.cpp:88`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。
- `src/kernel/include/kernel/kernel.hpp:459,467`：旧为 dispatch 串行/局部 mach_mutex（host publication 不统一）；新为表边界，保证所有 host/guest 读写用同一把锁。

其余进程表引用的逐点盘点（以下每个行号均在表边界内；原有无 Mach guard 的位置继续无局部锁，混合 guard 不再承担表保护）：

- `src/kernel/bsd/audit_session.cpp:106,107`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/events.cpp:1679,1680,1816,1817`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/network/nexus_control.cpp:47`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/network/nexus_options.cpp:71,72`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/network/process_sockets.cpp:29,30`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/credentials.cpp:101,102,144,145,182,183,210,211,243,244`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/diagnostics.cpp:18,19`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/fork.cpp:45`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/groups.hpp:18,21,31,32,35,39,40,41,58,59,62,72,75`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/information.cpp:51,54,84,85,86,172,174,231,233,292,294,295`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/job_control.hpp:19,31,39,50,53,54`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/memorystatus.cpp:76,77,96`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/persona.cpp:171,172`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/policy.cpp:42,43`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/resource_monitor.cpp:35,36,52,53`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/resource_usage.cpp:83,100`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/role.cpp:20,21`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/spawn.cpp:257,334,422`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/stackshot.cpp:22,175`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process/wait.cpp:34,35,95,97,100,101,148,180`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/process.cpp:167,168,338,339,345,346,364,558,559,623,883,894,895`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/security/code_signing.cpp:39,40`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/signal/child.cpp:25,26,31,32,36,60`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/bsd/signal/signal.cpp:108,109,239,240,398,399,438,456,457,487,488`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/core_surface_hle.cpp:90,91,586,587,760,761`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/core_surface_scanout.cpp:181,182`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/mobile_framebuffer_devices.cpp:81,82`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/mobile_framebuffer_hle.cpp:58,59,277,278`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/opengles_dispatch_hle.cpp:517`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/opengles_display_publication.cpp:102,103`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/graphics/opengles_hle.cpp:113,114,334,335`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/include/kernel/kernel_shared_state.hpp:556,557,1953,2105,2106,2117`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；identity/foreground helper；调用方先拥有表边界，再持混合设备 Mach guard。快照发布者拥有表边界。
- `src/kernel/iokit/mobile_file_integrity/service.cpp:91,92`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/kernel.cpp:406,407,615,626,628,630,632,657,659,786,787,1208,1209,1246,1247,1265,1266,1383,1401,1402,1515,2388,2389,2422,2430,2432,2436`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；方向 resolver 在外部只读发布快照，内部读表；其余为已列出的表边界入口或其同步回调。
- `src/kernel/mach/graphics_observer.cpp:70,71`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/input/graphics_services.cpp:147,148,160,161,166,193,194,212,213,249,250,634,635,728,730,1572,1573,1739,1741,1877,1879,1902,1905,1991,1993,2113,2114,2182,2183,2192,2193,2296,2297,2402,2406,2422,2423,2430,2431,2432,2487,2490,2492,2493,2496,2518,2526`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/ipc.cpp:279,280,315,316,340,341`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/notification_message.cpp:85,86`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/context.cpp:27,28`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/guarded_mig.hpp:74,75`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/limits.cpp:28,29`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/membership.cpp:22,23`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port/queries.hpp:148,149`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/port_message.cpp:109,110`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/processor/processor_set.cpp:200`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/rights_message.cpp:381,382`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/send.cpp:244,245`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/support.cpp:319,320,336,337,345,346,798`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/enumeration.cpp:33,34`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/info.cpp:60,61`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/lifecycle.hpp:56`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/special_ports.hpp:51,52,118,119`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/task/suspension.hpp:24,25,76,77`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/transport/message_trace.hpp:70,71`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。
- `src/kernel/mach/traps/task.cpp:62,65,105,108,148`：旧为局部 mach_mutex 或既有串行边界；新为表边界（外部方向 resolver 为 immutable snapshot）；dispatch 或其同步 provider/HLE 回调；混合 Mach guard 保护 IPC/设备状态。

保留的混合 guard：process.cpp exit/teardown 保护 process_kevent、sandbox、foreground 与 IPC teardown；information.cpp inspect 保护 task_trace/host port transaction；stackshot.cpp enumeration 读取 Mach thread registry；audit_session/persona/spawn 保护对应 registry/rights；graphics admission/publication guard 保护设备 scene/port 路由。3.1 将继续逐点核对所有保留的 Mach guard。

显示锁序核对：`kernel.cpp` frame-presented handler 的旧 `mach_mutex → presented_frames()` 改为先读取 frame count；semantic handler、submission helper、refresh scanout 均先读 display，再取 Mach 锁或在独立 Mach 作用域后调用 display。全 `src/` 直接 DisplayState 方法调用与 Mach guard 词法作用域无交集；方向 resolver 在边界外不取表锁/Mach 锁。
