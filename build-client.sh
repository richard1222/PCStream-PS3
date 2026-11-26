#!/bin/bash
export PATH=/opt/ps3sdk/ppu/bin:/opt/ps3sdk/bin:$PATH
cd /mnt/c/Users/nevin/Downloads/Apps/StreamPS3/stream-client || exit 1
rm -rf build streamps3_client.elf streamps3_client.self streamps3_client.fake.self streamps3_client.gnpdrm.pkg streamps3_client.pkg
make pkg > build.log 2>&1
echo "make exit: $?"
grep -i "error\|warning" build.log | head -30
echo "--- tail ---"
tail -6 build.log
ls -la *.pkg *.elf 2>/dev/null
