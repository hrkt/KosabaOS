#!/bin/sh
# Build the arm64 (AArch64) kernel and boot it in QEMU for 5 seconds.
#
# Board selection: BOARD=<name> picks kernel/boards/<name>/.
# Default is arm64-virt (QEMU aarch64 virt + GICv3).
#
# Toolchain selection (first match wins):
#   1. $CC / $QEMU environment variables, if set
#   2. Project-local tools in ../../../tools: aarch64-gcc + qemu-arm
#   3. System tools: aarch64-linux-gnu-gcc + qemu-system-aarch64
set -e
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
OUT="$REPO/build/arm64"
KCOMMON="$REPO/kernel/common"
KARCH="$REPO/kernel/arch/arm64"
KBOARDS="$REPO/kernel/boards"
mkdir -p "$OUT"
cd "$OUT"
TOOLS_DIR=$(CDPATH= cd -- "$REPO/../tools" 2>/dev/null && pwd || true)

if [ -z "$CC" ] && [ -n "$TOOLS_DIR" ] && [ -x "$TOOLS_DIR/aarch64-gcc/bin/aarch64-none-elf-gcc" ]; then
    CC="$TOOLS_DIR/aarch64-gcc/bin/aarch64-none-elf-gcc"
    OBJCOPY="$TOOLS_DIR/aarch64-gcc/bin/aarch64-none-elf-objcopy"
fi
if [ -z "$QEMU" ] && [ -n "$TOOLS_DIR" ] && [ -x "$TOOLS_DIR/qemu-arm/qemu-system-aarch64" ]; then
    QEMU="$TOOLS_DIR/qemu-arm/qemu-system-aarch64"
fi
CC=${CC:-aarch64-linux-gnu-gcc}
OBJCOPY=${OBJCOPY:-aarch64-linux-gnu-objcopy}
QEMU=${QEMU:-qemu-system-aarch64}
BOARD=${BOARD:-arm64-virt}
if [ ! -d "$KBOARDS/$BOARD" ]; then
    echo "build: unknown BOARD=$BOARD (no kernel/boards/$BOARD/)" >&2
    exit 1
fi
echo "build: CC=$CC"
echo "build: QEMU=$QEMU"
echo "build: BOARD=$BOARD"

UFLAGS="-march=armv8-a -ffreestanding -fno-pie -nostdlib -no-pie -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-z,max-page-size=4096 -I$REPO/userland -T $REPO/tools/build/user.ld"
KFLAGS="-march=armv8-a -mgeneral-regs-only -ffreestanding -fno-pie -nostdlib -no-pie -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-z,max-page-size=4096"

# User programs (embedded into kernel via arch/arm64/embed.S)
"$CC" $UFLAGS -o user.elf "$REPO/tests/guest/uprog.c"
"$CC" $UFLAGS -o nish.elf "$REPO/userland/system/nish.c"
"$CC" $UFLAGS -o chain.elf "$REPO/tests/guest/chain.c"
"$CC" $UFLAGS -o eat.elf "$REPO/tests/guest/eat.c"
"$CC" $UFLAGS -o uptime.elf "$REPO/tests/guest/uptime.c"
"$CC" $UFLAGS -o perf.elf "$REPO/tests/guest/perf.c"
"$CC" $UFLAGS -o ima.elf "$REPO/userland/apps/ima.c"
"$CC" $UFLAGS -o clock.elf "$REPO/userland/system/clock.c"
"$CC" $UFLAGS -o saver.elf "$REPO/userland/system/saverprog.c"
"$CC" $UFLAGS -o getty.elf "$REPO/userland/system/getty.c"
"$CC" $UFLAGS -o vtcon.elf "$REPO/userland/system/vtcon.c" "$REPO/userland/system/screen.c"
"$CC" $UFLAGS -o oledcon.elf "$REPO/userland/system/oledcon.c" "$REPO/userland/system/screen.c"
"$CC" $UFLAGS -o ed.elf "$REPO/userland/apps/ed.c"
"$CC" $UFLAGS -o ptr.elf "$REPO/tests/guest/ptr.c"
"$CC" $UFLAGS -o wm.elf "$REPO/userland/apps/wm.c"
"$CC" $UFLAGS -o paint.elf "$REPO/userland/apps/paint.c"
"$CC" $UFLAGS -o seek.elf "$REPO/tests/guest/seek.c"
"$CC" $UFLAGS -o fdtest.elf "$REPO/tests/guest/fdtest.c"
"$CC" $UFLAGS -o redirtest.elf "$REPO/tests/guest/redirtest.c"
"$CC" $UFLAGS -o stattest.elf "$REPO/tests/guest/stattest.c"
"$CC" $UFLAGS -o pipetest.elf "$REPO/tests/guest/pipetest.c"
"$CC" $UFLAGS -o iovtest.elf "$REPO/tests/guest/iovtest.c"
"$CC" $UFLAGS -o sigtest.elf "$REPO/tests/guest/sigtest.c"
"$CC" $UFLAGS -o envtest.elf "$REPO/tests/guest/envtest.c"
"$CC" $UFLAGS -o envold.elf "$REPO/tests/guest/envold.c"
"$CC" $UFLAGS -o devtest.elf "$REPO/tests/guest/devtest.c"
"$CC" $UFLAGS -o mmaptest.elf "$REPO/tests/guest/mmaptest.c"
"$CC" $UFLAGS -o uux.elf "$REPO/userland/apps/uux.c"
"$CC" $UFLAGS -o man.elf "$REPO/userland/system/man.c"
"$CC" $UFLAGS -o uname.elf "$REPO/userland/system/uname.c"
"$CC" $UFLAGS -o locktest.elf "$REPO/tests/guest/locktest.c"
"$CC" $UFLAGS -o fattest.elf "$REPO/tests/guest/fattest.c"
"$CC" $UFLAGS -o oled.elf "$REPO/userland/apps/oled.c"
"$CC" $UFLAGS -o vol.elf "$REPO/userland/apps/vol.c"
"$CC" $UFLAGS -o misalign.elf "$REPO/tests/guest/misalign.c"
"$CC" $UFLAGS -o badinsn.elf "$REPO/tests/guest/badinsn.c"
"$CC" $UFLAGS -o atest.elf "$REPO/tests/guest/atest.c"
"$CC" $UFLAGS -o fptest.elf "$REPO/tests/guest/fptest.c"
"$CC" $UFLAGS -o tone.elf "$REPO/tests/guest/tone.c"
"$CC" $UFLAGS -o slow.elf "$REPO/tests/guest/slow.c"
"$CC" $UFLAGS -o crash.elf "$REPO/tests/guest/crash.c"
"$CC" $UFLAGS -o nap.elf "$REPO/tests/guest/nap.c"
"$CC" $UFLAGS -o keywait.elf "$REPO/tests/guest/keywait.c"
"$CC" $UFLAGS -o top.elf "$REPO/userland/apps/top.c"
"$CC" $UFLAGS -o sl.elf "$REPO/userland/apps/sl.c"
"$CC" -O2 $UFLAGS -o xmas.elf "$REPO/userland/apps/xmas.c"
"$CC" $UFLAGS -o copy.elf "$REPO/userland/apps/copy.c"
"$CC" $UFLAGS -o gdemo.elf "$REPO/tests/guest/gdemo.c"
"$CC" $UFLAGS -o gjob.elf "$REPO/tests/guest/gjob.c"

SAVER_DEFINE=""
if [ -n "${SAVER_TEST:-}" ]; then
    SAVER_DEFINE=-DSAVER_TEST
    echo "build: screensaver TEST threshold (4s)"
fi
WDT_DEFINE=""
if [ -n "${WDT_TEST:-}" ]; then
    WDT_DEFINE=-DWDT_TEST
    echo "build: watchdog TEST"
fi

if [ "$BOARD" = arm64-virt ] || [ "$BOARD" = krane ]; then
    python3 "$REPO/tests/host/make_test_wav.py" test.wav
    python3 "$REPO/tools/image/make_sd_image.py" sd.img UPROG.ELF=user.elf TEST.WAV=test.wav
fi

if [ -z "${KERNEL_VERSION:-}" ]; then
    KERNEL_VERSION=$(git describe --always --dirty --abbrev=7 2>/dev/null || echo unknown)
    case "$KERNEL_VERSION" in
        unknown|*-dirty) ;;
        *)
            if [ -n "$(git status --porcelain 2>/dev/null)" ]; then
                KERNEL_VERSION="$KERNEL_VERSION-dirty"
            fi
            ;;
    esac
fi
echo "build: KERNEL_VERSION=$KERNEL_VERSION"

if [ -z "${KOSABA_BUILD_NUMBER:-}" ]; then
    KOSABA_BUILD_NUMBER=$(git rev-list --count HEAD 2>/dev/null || echo unknown)
fi
case "$KOSABA_BUILD_NUMBER" in
    *[!0-9]*|"") KOSABA_BUILD_NUMBER=unknown ;;
esac
echo "build: KOSABA_BUILD_NUMBER=$KOSABA_BUILD_NUMBER"

if [ -z "${KOSABAOS_VERSION:-}" ]; then
    KOSABAOS_VERSION=$(tr -d ' \t\r\n' < "$REPO/VERSION" 2>/dev/null || echo unknown)
fi
case "$KOSABAOS_VERSION" in
    *[!0-9A-Za-z.-]*|"") KOSABAOS_VERSION=unknown ;;
esac
echo "build: KOSABAOS_VERSION=$KOSABAOS_VERSION"

KOSABA_KERNEL_MAJOR=$(echo "$KOSABAOS_VERSION" | cut -d. -f1)
KOSABA_KERNEL_MINOR=$(echo "$KOSABAOS_VERSION" | cut -d. -f2)
KOSABA_KERNEL_PATCH=$(echo "$KOSABAOS_VERSION" | cut -d. -f3 | cut -d- -f1)
for v in KOSABA_KERNEL_MAJOR KOSABA_KERNEL_MINOR KOSABA_KERNEL_PATCH; do
    eval "case \"\$$v\" in *[!0-9]*|\"\") $v=0 ;; esac"
done

KOSABA_PID_MAX=${KOSABA_PID_MAX:-99999}
echo "build: KOSABA_PID_MAX=$KOSABA_PID_MAX"

"$CC" $KFLAGS \
    -DKERNEL_VERSION="\"$KERNEL_VERSION\"" \
    -DKOSABAOS_VERSION="\"$KOSABAOS_VERSION\"" \
    -DKOSABA_BUILD_NUMBER="\"$KOSABA_BUILD_NUMBER\"" \
    -DKOSABA_PID_MAX=$KOSABA_PID_MAX \
    -DKOSABA_KERNEL_MAJOR=$KOSABA_KERNEL_MAJOR \
    -DKOSABA_KERNEL_MINOR=$KOSABA_KERNEL_MINOR \
    -DKOSABA_KERNEL_PATCH=$KOSABA_KERNEL_PATCH \
    $SAVER_DEFINE $WDT_DEFINE \
    -I"$KCOMMON" -I"$KARCH" -I"$KBOARDS/$BOARD" -I"$OUT" \
    -T "$KBOARDS/$BOARD/kernel.ld" \
    -o kernel.elf \
    "$KBOARDS/$BOARD"/*.S "$KCOMMON/kernel.c" "$KBOARDS/$BOARD"/*.c \
    "$KARCH/trap.S" "$KARCH/trap.c" "$KARCH/uaccess.c" "$KARCH/vm.c" \
    "$KCOMMON/page.c" "$KCOMMON/mem.c" "$KCOMMON/klog.c" "$KCOMMON/time.c" \
    "$KCOMMON/fdt.c" \
    "$KARCH/user.S" "$KARCH/embed.S" "$KCOMMON/proc.c" "$KCOMMON/uproc.c" \
    "$KCOMMON/syscall.c" "$KARCH/switch.S" "$KCOMMON/elf.c" \
    "$KCOMMON/fs.c" "$KCOMMON/fat.c" "$KCOMMON/vfs.c" "$KCOMMON/path.c" \
    "$KCOMMON/fd.c" "$KCOMMON/kfs.c" "$KCOMMON/gfx.c" "$KCOMMON/audio.c" \
    "$KCOMMON/saver.c" "$KCOMMON/ssd1315.c" "$KARCH/smp.c" \
    "$KCOMMON/input.c" "$KCOMMON/console.c" "$KCOMMON/signal.c" \
    "$KCOMMON/bridge.c" "$KCOMMON/host_audio.c"

"$OBJCOPY" -O binary kernel.elf kernel.bin

if [ -z "${BUILD_NO_RUN:-}" ] && [ "$BOARD" = arm64-virt ]; then
    timeout 5 "$QEMU" -machine virt,gic-version=3 -cpu cortex-a53 -m 256M -nographic -kernel kernel.elf || true
fi
