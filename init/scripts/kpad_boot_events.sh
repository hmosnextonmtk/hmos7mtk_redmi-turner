#!/system/bin/sh
# b411: marker so the installer can prove init really started this service
# (it carries the bootevents declared in /system/etc/init.cfg).
echo started > /data/harmony-logs/bootevents_started 2>/dev/null || true
while true; do sleep 3600; done
