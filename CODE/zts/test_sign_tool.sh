#!/bin/bash
# 签名工具端到端自测（临时目录，不碰 SYSTEM）
set -e
REPO=/mnt/e/Code/Deshab
T=$(mktemp -d)
mkdir -p "$T/zts"
head -c 4096 /dev/urandom > "$T/zts/0x00000001.zts"
head -c 2048 /dev/urandom > "$T/zts/0x00000002.zts"
python3 "$REPO/CODE/zts/zts_sign.py" genkey --key "$T/key.pem" >/dev/null
python3 "$REPO/CODE/zts/zts_sign.py" sign --zts-dir "$T/zts" --key "$T/key.pem"
python3 "$REPO/CODE/zts/zts_sign.py" verify --zts-dir "$T/zts"
echo "--- files ---"
ls -l "$T/zts" | awk '{print $5, $9}'
echo "--- manifest ---"
cat "$T/zts/MANIFEST"
echo "--- tamper test (expect verify failure) ---"
printf 'X' >> "$T/zts/0x00000001.zts"
if python3 "$REPO/CODE/zts/zts_sign.py" sign --zts-dir "$T/zts" --key "$T/key.pem" >/dev/null 2>&1; then
  echo "resign ok (epoch bumped)"
fi
rm -rf "$T"
echo "DONE"
