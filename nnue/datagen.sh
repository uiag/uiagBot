#!/bin/sh
# Start `count` self-play generators with consecutive seeds and wait for them.
#     sh nnue/datagen.sh first_seed count [extra datagen args]
#     NET=../nnue/work/nets/x.bin sh nnue/datagen.sh 7 6   # another net
# PREFIX=spd names the files spd_<seed>.bin instead of sp_<seed>.bin.
# Stop one cleanly with: touch nnue/selfplay/<prefix>_<seed>.bin.stop
cd "$(dirname "$0")/../engine" || exit 1
EXE=${EXE:-./ce.exe}
first=$1; count=$2; shift 2
i=0
while [ "$i" -lt "$count" ]; do
    s=$((first + i))
    if [ -n "$NET" ]; then
        echo "net $NET" >> ../nnue/selfplay/${PREFIX:-sp}_$s.log
        $EXE --net "$NET" datagen out=../nnue/selfplay/${PREFIX:-sp}_$s.bin seed=$s nodes=5000 \
            book=../testsuite/suites/openings_big.epd "$@" 2>>../nnue/selfplay/${PREFIX:-sp}_$s.log &
    else
        $EXE datagen out=../nnue/selfplay/${PREFIX:-sp}_$s.bin seed=$s nodes=5000 \
            book=../testsuite/suites/openings_big.epd "$@" 2>>../nnue/selfplay/${PREFIX:-sp}_$s.log &
    fi
    i=$((i + 1))
done
wait
echo "generators $first..$((first + count - 1)) finished"
