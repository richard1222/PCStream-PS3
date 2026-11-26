#!/bin/bash
export PATH=/opt/ps3sdk/ppu/bin:/opt/ps3sdk/bin:$PATH
cd /mnt/c/Users/nevin/Downloads/Apps/StreamPS3/stream-client || exit 1
touch package/ICON0.PNG package/PIC1.PNG
make pkg > rebuild-art.log 2>&1
echo "make exit: $?"
tail -8 rebuild-art.log
ls -la streamps3_client.pkg streamps3_client.gnpdrm.pkg
ls -la build/pkg/
sha256sum streamps3_client.pkg streamps3_client.gnpdrm.pkg
