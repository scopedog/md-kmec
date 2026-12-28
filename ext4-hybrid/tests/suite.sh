#!/bin/bash
# suite.sh (root, on the VM): everything, one after another; s-*.out, s-done at the end
cd ${H:-$(dirname $(readlink -f $0))}; rm -f s-*.out s-done
bash h7.sh > s-h7.out 2>&1; bash h6.sh > s-h6.out 2>&1; bash h5.sh > s-h5.out 2>&1
CASES="100:4k:psync 100000:4k:libaio 100000:20k:libaio 100:64k:libaio 0:12k:libaio 100:mix:libaio 100000:mix:psync 100:16k:psync" SZ=50M bash h1.sh > s-h1.out 2>&1
bash h2.sh > s-h2.out 2>&1; bash h4.sh > s-h4.out 2>&1; bash h8.sh > s-h8.out 2>&1; bash h9.sh > s-h9.out 2>&1; bash h10.sh > s-h10.out 2>&1
CASES="hyb:4096:32:100 hyb:4096:5:100 ctl:4096:32 hyb:65536:8:100 hyb:12288:6:100 hyb:16384:3:100 hyb:4096:32:100000 ctl:16384:16" bash h3.sh > s-h3.out 2>&1
# synced overwrites of a small file whose pieces lie on whole stripes; and new files
MBN=16 MEMBERS="0 3 6 9" CASES="hyb:65536:16:100000:100::new hyb:65536:16:100000:100::new hyb:65536:16:100000:100::new" bash h3.sh > s-h3s.out 2>&1
CASES="hyb:4096:32:100000:0::new hyb:65536:16:100000:5::new ctl:4096:16:100000:0::new" bash h3.sh > s-h3n.out 2>&1
# overwrites of what we placed ourselves, in place: no free stripe; one synced 4K or 16K write after another
MBN=16 NOFREE=1 MEMBERS="0 3 6 9" CASES="hyb:65536:16:100000:100::new hyb:32768:16:100000:50::new" bash h3.sh > s-h3f.out 2>&1
SEQ=1 MBN=2 CUT=2 MEMBERS="0 3 6 9" CASES="hyb:4096:32:100000:100::new hyb:16384:16:100000:100::new" bash h3.sh > s-h3q.out 2>&1
# overwrites of 1 MiB that go the usual ext4 way and lie across two rows, in a file in one piece
MEM=512 AT=40960 MEMBERS="0 3 6 9" CASES="hyb:1048576:4:100000 hyb:1048576:4:100000 hyb:1048576:4:100000" bash h3.sh > s-h3u.out 2>&1
echo ALLDONE > s-done
