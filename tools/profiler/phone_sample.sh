#!/system/bin/sh
# Power, battery temperature, game CPU time and GPU load on the phone, every 2 s for 90 s.
#   adb push tools/profiler/phone_sample.sh /data/local/tmp/
#   adb shell sh /data/local/tmp/phone_sample.sh [package] > telemetry.txt
# Lines: T uptime, I current/voltage (with dumpsys), P utime+stime ticks, G GPU busy and clock.
pkg=${1:-dev.unchartedandroid.aotdev}
pid=$(pidof "$pkg") || { echo "$pkg is not running"; exit 1; }
i=0
while [ $i -lt 45 ]; do
  echo "T $(cut -d' ' -f1 /proc/uptime)"
  echo "I $(cat /sys/class/power_supply/battery/current_now 2>/dev/null) V $(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)"
  dumpsys battery | grep -E 'current now|  voltage|temperature|powered: true'
  echo "P $(awk '{print $14+$15}' /proc/$pid/stat)"
  echo "G $(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage 2>/dev/null) $(cat /sys/class/kgsl/kgsl-3d0/gpuclk 2>/dev/null)"
  i=$((i+1)); sleep 2
done
dumpsys thermalservice | sed -n '/Current temperatures/,/Current cooling/p'
getconf CLK_TCK
