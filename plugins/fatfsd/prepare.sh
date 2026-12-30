# FatFs's sources without its ffconf.h, which they would take before ours (config/): build/fatfs. Run by build.sh.
from=fatfsd/fatfs/source
[ -f $from/ff.c ] || { echo "$from missing: git submodule update --init" >&2; exit 1; }
mkdir -p build/fatfs
cp $from/{ff.c,ff.h,ffunicode.c,diskio.h} build/fatfs/
