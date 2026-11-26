#!/bin/bash
P=$(find /opt/ps3sdk -name "pkg.py" 2>/dev/null | head -1)
cd /mnt/c/Users/nevin/Downloads/Apps/StreamPS3/stream-client || exit 1
echo "pkg.py: $P"
python3 "$P" list streamps3_client.pkg
