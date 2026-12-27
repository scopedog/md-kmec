# env.sh: sourced by the tests.  Taken from the environment, or found here:
#   KO     the ext4.ko to test (default: the tree of the running kernel, next to this directory)
#   SUPER  a built mdraid-super checkout; without it the installed raidkm, isal_lib and mdadm are used
#   MDADM  the mdadm of the raidkm release
H=${H:-$(dirname $(readlink -f $0))}
case $(uname -r) in *.el10_2*) EL=el10_2;; *) EL=el10_3;; esac
KO=${KO:-$H/../ext4-$EL/ext4.ko}
MDADM=${MDADM:-${SUPER:+$SUPER/mdadm/mdadm}}; MDADM=${MDADM:-mdadm}
[ $(id -u) = 0 ] || { echo "run as root"; exit 1; }
[ -e $KO ] || { echo "no $KO: run make first"; exit 1; }
load_raidkm() {
  modprobe -a jbd2 mbcache async_tx async_memcpy async_xor async_pq async_raid6_recov 2>/dev/null
  lsmod | grep -q ^raidkm && return 0
  [ -n "$SUPER" ] || { modprobe raidkm; return; }
  lsmod | grep -q ^isal_lib || insmod $(find $SUPER/kernel -name isal_lib.ko | head -1) || return 1
  insmod $SUPER/md-kmec/km/raidkm.ko
}
load_raidkm || { echo "raidkm cannot be loaded"; exit 1; }
