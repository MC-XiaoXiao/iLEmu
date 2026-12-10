# iOS 4.2.1 SpringBoard folder abort

Opening Utilities on iPhone3,1 / 8C148 aborted SpringBoard with signal 6;
launchd then restarted it. The same failure occurred with the folder created on
iPad1,1 / 8C148.

## Cause and ABI boundary

`SBLinenView::_createDataWithMappedFile:` asks NSFileManager for the size of
`com.apple.SpringBoard.folderSwitcherLinen.*` before mapping the background.
The file exists and stat64 returns its correct size. However, Foundation also
opens it to query its data-protection class. Rejecting that fcntl makes
`attributesOfItemAtPath:error:` return nil, so no mapping is attempted. The
subsequent missing image raises NSException when the folder is opened.

The original firmware Foundation binaries establish two different layouts:

| Firmware | Query | Set | Query instruction | Set instruction |
| --- | ---: | ---: | --- | --- |
| iPhone3,1 4.2.1 / 8C148 | 62 | 63 | `0x336449c4` | `0x3362b0a8` |
| iPhone3,1 4.3 / 8F190 | 63 | 64 | `0x31a8acc0` | `0x31a8c970` |

Both builds select the coarse `Ios4` generation, whose reported kernel release
is always 11.0.0. This command collision therefore uses the retained firmware
build: early generation-8 trains before 8F use 62/63, and 8F onward retain
63/64. Other generations retain their existing command layout. The existing
vnode permissions, protection-class persistence, validation and notifications
remain in the common implementation. Treating 62 as an additional query alone
would still misinterpret the early setter at 63 as a query.

## Regression probe

`tools/guest/file_protection_probe.S` runs real ARM32 BSD syscalls through the
product kernel. It checks an initial query with a nonzero unused argument,
set/query round trips, persistence after reopening read-only, rejection of an
invalid class without mutation, mapped file contents, the other layout's
unsupported command, and EBADF. It prints `PASS file protection` and exits 0;
failure exits with the numbered step (1–12).

Build from the source-repository directory using Clang and an ARM-capable
cctools ld. Use a disposable writable copy of the 8C148 rootfs:

```sh
probe_dir=$(mktemp -d)
test_rootfs=/path/to/disposable-rootfs
cctools_ld=../external/cctools-port/cctools/ld64/src/ld/ld

for layout in legacy modern; do
    if test "$layout" = legacy; then
        get_cmd=62; set_cmd=63
    else
        get_cmd=63; set_cmd=64
    fi
    clang -target armv7-apple-darwin -miphoneos-version-min=4.0 \
        -DGET_CMD="$get_cmd" -DSET_CMD="$set_cmd" \
        -c tools/guest/file_protection_probe.S -o "$probe_dir/$layout.o"
    "$cctools_ld" -arch armv7 -ios_version_min 4.0 -e _start \
        -o "$test_rootfs/private/var/tmp/protection-$layout" \
        "$probe_dir/$layout.o"
done

for build in 8A293 8C148 8E128 8F190 9A334 10A405; do
    case "$build" in
        8A293|8C148|8E128) layout=legacy ;;
        *) layout=modern ;;
    esac
    ./build/ilemu boot --rootfs "$test_rootfs" --ios-build "$build" \
        --binary "/var/tmp/protection-$layout" \
        --host-cache "$probe_dir/cache" --output "$probe_dir/$build.log"
    rg -q '^PASS file protection$' "$probe_dir/$build.log" || exit 1
    rg -Fq '[process] exit pid=1 status=0' "$probe_dir/$build.log" || exit 1
done
```

These overrides test kernel command routing on the same rootfs; they do not
claim full firmware boots for all six versions. The saved pre-fix binary fails
the 8C148 probe at step 2 (unsupported command 62); the fix passes all six.

Runtime acceptance uses original 8C148 iPhone and iPad firmware, hardware Vulkan
and the native control channel, with no guest binary patches. Compare snapshots
and SpringBoard's PID before and after opening, closing and reopening the
folder, including a boot after removing only the linen files from the test
copy's cache. Also launch an application from the folder and return Home.
The original abort changes the PID; successful acceptance preserves it.

Verified with the fix:

| Firmware / execution | Scenario | Result |
| --- | --- | --- |
| iPhone3,1 / 8C148, 2 cores | Existing cache, five folder opens, Calculator launch and Home return | SpringBoard PID 25 retained |
| iPhone3,1 / 8C148, 1 core | Linen cache removed, two opens and closes | Four cache mappings; PID 25 retained |
| iPad1,1 / 8C148, 1 core | Linen cache removed, three opens and closes | Six cache mappings; PID 25 retained |

All sessions exited normally through `quit`. The Release build, six probe
configurations, and `ilemu smoke --cores 2` passed. The 4.3 check above is a
firmware binary audit plus a syscall probe, not a full 4.3 UI acceptance run.
