#!/bin/bash
# run-its-track.sh：用 GITS_OPR 的 Trial/Track 直接观察"写入到没到 ITS"。不改 TADDR，不影响 ssh。
# 默认硬件参数来自 Radxa ROCK 5T，可通过 MSIPROBE_BDF/IF/IRQ_PAT/DEVID/NVME_DEVID 覆盖。
set -u
. "$(dirname "$0")/lab-common.sh"
DEVID=${MSIPROBE_DEVID:-0x2100}
NVME_DEVID=${MSIPROBE_NVME_DEVID:-0x1100}
I0=0xFE640030; I1=0xFE660030
trap 'restore; "$P" opr 0 4 0 0 >/dev/null 2>&1 || true; "$P" opr 1 4 0 0 >/dev/null 2>&1 || true' EXIT
echo "ORIG addr=$O_HI:$O_LO data=$O_DATA (DEVID=$DEVID NVME_DEVID=$NVME_DEVID)"; trigger

echo "== A1 Trial ITS0 dev $DEVID ev 0 (normal mapping)"; $P opr 0 1 "$DEVID" 0 | tail -1
echo "== A2 Trial ITS0 dev $DEVID ev 0x1c8 (unmapped event)"; $P opr 0 1 "$DEVID" 0x1c8 | tail -1
echo "== A3 Trial ITS1 dev $DEVID ev 0 (device not mapped in ITS1)"; $P opr 1 1 "$DEVID" 0 | tail -1
echo "== A3b Trial ITS1 dev $NVME_DEVID ev 0 (NVMe queue 0)"; $P opr 1 1 "$NVME_DEVID" 0 | tail -1

echo "== A4 Track ITS0 ($DEVID, 0), normal MSI"
$P opr 0 0 "$DEVID" 0 | tail -1; echo "  before trigger: $(opsr $I0)"; trigger; echo "  after trigger:  $(opsr $I0)"

echo "== A5 Track ITS0 ($DEVID, 0x1c8); MSI -> ITS0 page with unmapped event 0x1c8"
$P opr 0 0 "$DEVID" 0x1c8 | tail -1; echo "  armed:  $(opsr $I0)"
setmsi fe650040 00000000 01c8; trigger; echo "  after:  $(opsr $I0)"; restore

echo "== A6 Track on both ITS ($DEVID, 0x1c8); MSI -> ITS1 page 0xFE670040"
$P opr 0 0 "$DEVID" 0x1c8 | tail -1; $P opr 1 0 "$DEVID" 0x1c8 | tail -1
echo "  armed: ITS0 $(opsr $I0) | ITS1 $(opsr $I1)"
setmsi fe670040 00000000 01c8; trigger
echo "  after: ITS0 $(opsr $I0) | ITS1 $(opsr $I1)"; restore

echo "== A7 Track ITS0 ($DEVID, 0x1c8); MSI -> GICA 0xFE610040 (TADDR untouched)"
$P opr 0 0 "$DEVID" 0x1c8 | tail -1; setmsi fe610040 00000000 01c8; trigger; echo "  after: ITS0 $(opsr $I0)"; restore

echo "== abort tracks"; $P opr 0 4 0 0 | tail -1; $P opr 1 4 0 0 | tail -1
trap - EXIT
echo "== restored:"; trigger
newlog
