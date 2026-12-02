#!/bin/bash
# mkram.sh <Image> <dtb> <out.img>: RAM-only image for `fastboot boot`
set -euo pipefail
I=$(realpath $1); D=$(realpath $2); OUT=$(realpath -m $3); W=$(mktemp -d); S=$(dirname $(realpath $0))/shim
IS=$(python3 -I -c "import struct;print(struct.unpack('<Q',open('$I','rb').read(24)[16:24])[0]+0x200000)")
C="clang ${NOWDT:+-DNOWDT} --target=aarch64-linux-gnu -c -O1 -ffreestanding -fno-stack-protector -mgeneral-regs-only -mstrict-align -fno-vectorize -fno-jump-tables -fpic"
$C -DIMAGE_SIZE=$IS -DDTB_OFF=0x10000 -DKERNEL_OFF=0x200000 $S/shim.S -o $W/s.o
$C $S/fixmem.c -o $W/f.o
ld.lld -T $S/shim.ld $W/s.o $W/f.o -o $W/s.elf
llvm-objcopy -O binary -j .text $W/s.elf $W/s.bin
[ $(stat -c %s $W/s.bin) -lt $((0x8000)) ]
[ -z "${KEEP:-}" ] || { cp $W/s.elf $KEEP; llvm-readelf -S $W/s.elf; }
python3 -I - $W/s.bin $D $I $W/k <<'P'
import sys
s,d,i=[open(x,'rb').read() for x in sys.argv[1:4]]
b=s.ljust(0x10000,b'\0')+d
assert len(b)<0x200000
open(sys.argv[4],'wb').write(b.ljust(0x200000,b'\0')+i)
P
gzip -9 -c $W/k > $W/k.gz; printf '' | gzip > $W/rd
mkbootimg --header_version 4 --kernel $W/k.gz --ramdisk $W/rd -o $OUT
ls -la $OUT; rm -rf $W
