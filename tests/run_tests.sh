#!/bin/sh
# Build and run the portable C unit tests with the host compiler (gcc/clang),
# then the Python host tests. Used on Linux and in CI.
set -eu
cd "$(dirname "$0")"
CC=${CC:-cc}
CFLAGS="-std=c99 -O2 -Wall -Wextra -Werror -I../common"
SRC="../common/vsgw_proto.c ../common/catalogue_gen.c"
mkdir -p build
$CC $CFLAGS -o build/test_proto test_proto.c $SRC -lm
$CC $CFLAGS -o build/test_vectors test_vectors.c $SRC -lm
./build/test_proto
./build/test_vectors vectors/frames.txt
cd ..
python3 -m unittest discover -s tests -p "test_*.py"
