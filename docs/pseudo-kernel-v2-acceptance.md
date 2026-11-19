# V2 alternating acceptance

Five baseline/HEAD pairs, 120 seconds each, pristine iPhone5,1 10A405 roots; one fixed binary per side. Builds and regressions completed before measurements. All ten runs exited 0 without memory-stop and reached at least 151 distinct bootstrap check-in requests. These are request milestones, not proof that each service initialized successfully.

Cohorts require identical fork/vfork counts and the exact service set. Unmatched cohorts are listed separately and excluded from comparisons. Service-set equality and run membership are retained in the JSON summary. Metrics show median [min, max]; small cohorts and guest restart variability limit conclusions.

## C1: fork/vfork=92/4, 174 services

baseline: v2-accept-baseline-5; head: v2-accept-head-1, v2-accept-head-3, v2-accept-head-5

| Metric | baseline median [min, max] | HEAD median [min, max] | median change |
| --- | ---: | ---: | ---: |
| fsck (s) | 2.616 [2.616, 2.616] | 2.597 [2.577, 2.636] | -0.71% |
| SpringBoard exec (s) | 13.121 [13.121, 13.121] | 12.979 [12.481, 13.158] | -1.08% |
| 151 requests (s) | 46.064 [46.064, 46.064] | 44.707 [43.709, 44.953] | -2.95% |
| peak RSS (MiB) | 4290.219 [4290.219, 4290.219] | 4286.617 [4194.594, 4381.734] | -0.08% |
| CPU execution (s) | 55.427 [55.427, 55.427] | 57.339 [56.025, 57.619] | +3.45% |
| JIT translation (s) | 11.156 [11.156, 11.156] | 11.481 [11.247, 11.673] | +2.91% |
| clone p95 (us) | 550.000 [550.000, 550.000] | 110.000 [100.000, 140.000] | -80.00% |
| event poll (s) | 4.076 [4.076, 4.076] | 2.246 [2.217, 2.251] | -44.91% |
| event delivery (s) | 3.511 [3.511, 3.511] | 0.835 [0.826, 0.835] | -76.21% |
| svc | 476159.000 [476159.000, 476159.000] | 472239.000 [469078.000, 478137.000] | -0.82% |
| cpu ticks | 8506128312.000 [8506128312.000, 8506128312.000] | 8464574410.000 [8448859210.000, 8473870874.000] | -0.49% |

## Unmatched cohorts

### C2: fork/vfork=92/4, 171 services

head: v2-accept-head-2, v2-accept-head-4

Descriptive statistics for this unmatched workload only; excluded from cross-version comparisons.

| Metric | side | median [min, max] |
| --- | --- | ---: |
| fsck (s) | head | 2.810 [2.595, 3.025] |
| SpringBoard exec (s) | head | 12.891 [12.584, 13.199] |
| 151 requests (s) | head | 46.304 [46.004, 46.604] |
| peak RSS (MiB) | head | 4331.467 [4327.234, 4335.699] |
| CPU execution (s) | head | 55.706 [54.930, 56.483] |
| JIT translation (s) | head | 11.171 [11.144, 11.198] |
| clone p95 (us) | head | 110.000 [100.000, 120.000] |
| event poll (s) | head | 2.188 [2.143, 2.233] |
| event delivery (s) | head | 0.835 [0.816, 0.854] |
| svc | head | 462713.500 [462282.000, 463145.000] |
| cpu ticks | head | 8373606495.000 [8365664207.000, 8381548783.000] |

### C3: fork/vfork=93/4, 174 services

baseline: v2-accept-baseline-2

Descriptive statistics for this unmatched workload only; excluded from cross-version comparisons.

| Metric | side | median [min, max] |
| --- | --- | ---: |
| fsck (s) | baseline | 2.565 [2.565, 2.565] |
| SpringBoard exec (s) | baseline | 12.678 [12.678, 12.678] |
| 151 requests (s) | baseline | 47.618 [47.618, 47.618] |
| peak RSS (MiB) | baseline | 4231.250 [4231.250, 4231.250] |
| CPU execution (s) | baseline | 58.819 [58.819, 58.819] |
| JIT translation (s) | baseline | 11.800 [11.800, 11.800] |
| clone p95 (us) | baseline | 590.000 [590.000, 590.000] |
| event poll (s) | baseline | 4.363 [4.363, 4.363] |
| event delivery (s) | baseline | 3.739 [3.739, 3.739] |
| svc | baseline | 469861.000 [469861.000, 469861.000] |
| cpu ticks | baseline | 8462898886.000 [8462898886.000, 8462898886.000] |

### C4: fork/vfork=94/4, 175 services

baseline: v2-accept-baseline-1, v2-accept-baseline-3, v2-accept-baseline-4

Descriptive statistics for this unmatched workload only; excluded from cross-version comparisons.

| Metric | side | median [min, max] |
| --- | --- | ---: |
| fsck (s) | baseline | 2.638 [2.617, 2.649] |
| SpringBoard exec (s) | baseline | 12.866 [12.815, 12.883] |
| 151 requests (s) | baseline | 47.270 [46.824, 47.649] |
| peak RSS (MiB) | baseline | 4267.758 [4176.805, 4313.680] |
| CPU execution (s) | baseline | 56.987 [56.546, 57.410] |
| JIT translation (s) | baseline | 11.515 [11.455, 11.591] |
| clone p95 (us) | baseline | 550.000 [460.000, 580.000] |
| event poll (s) | baseline | 4.125 [4.090, 4.157] |
| event delivery (s) | baseline | 3.540 [3.535, 3.592] |
| svc | baseline | 475606.000 [473697.000, 483795.000] |
| cpu ticks | baseline | 8570188879.000 [8542559415.000, 8659108977.000] |


## Every round

| Run | cohort | fork/vfork/spawn | services | fsck / SpringBoard / 151 (s) | peak RSS (MiB) |
| --- | --- | --- | ---: | --- | ---: |
| v2-accept-baseline-1 | C4 | 94/4/89 | 175 | 2.649 / 12.883 / 47.649 | 4313.680 |
| v2-accept-head-1 | C1 | 92/4/87 | 174 | 2.577 / 13.158 / 44.707 | 4381.734 |
| v2-accept-baseline-2 | C3 | 93/4/88 | 174 | 2.565 / 12.678 / 47.618 | 4231.250 |
| v2-accept-head-2 | C2 | 92/4/87 | 171 | 3.025 / 13.199 / 46.004 | 4335.699 |
| v2-accept-baseline-3 | C4 | 94/4/89 | 175 | 2.638 / 12.815 / 47.270 | 4267.758 |
| v2-accept-head-3 | C1 | 92/4/87 | 174 | 2.597 / 12.481 / 44.953 | 4194.594 |
| v2-accept-baseline-4 | C4 | 94/4/89 | 175 | 2.617 / 12.866 / 46.824 | 4176.805 |
| v2-accept-head-4 | C2 | 92/4/87 | 171 | 2.595 / 12.584 / 46.604 | 4327.234 |
| v2-accept-baseline-5 | C1 | 92/4/87 | 174 | 2.616 / 13.121 / 46.064 | 4290.219 |
| v2-accept-head-5 | C1 | 92/4/87 | 174 | 2.636 / 12.979 / 43.709 | 4286.617 |

Full per-round service sets, image counts, guest signal exits, timing/performance values, and VM diagnostics are committed in `pseudo-kernel-v2-acceptance.json`. Raw `../runs/v2-accept-*` logs, stdout and timing traces, the profiler/summarizer scripts, and `build/runs/goal-v2-*` drivers are local untracked artifacts. The manifest includes executable hashes, the measured source commit, machine and CPU details. The final documentation commit does not alter measured product sources.
