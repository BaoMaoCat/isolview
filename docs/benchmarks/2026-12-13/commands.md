# Benchmark command log

English | [简体中文](commands.zh-CN.md)

These commands record one run on the test device. The mounts, PIDs and paths are specific to that run. The tables summarize each round. Individual call timings were not retained. In `raw.csv`, `r` uses standard warm-up and `s` adds CPU warm-up. View 0 is the host and 1 is the isolated view. In `focus.csv`, 0 reuses one name, 1 rotates through 32 names and 2 uses a fresh name each time.

```powershell
adb devices -l
adb shell 'cat /proc/isolation/status' | Set-Content before.txt -Encoding utf8
adb shell 'sha256sum /proc/isolation/config'
"$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/<host-tag>/bin/aarch64-linux-android35-clang" -O2 -static -Wall -o probe probe.c
adb shell 'mkdir -m 700 /data/local/tmp/ivbm_01a26d08'
adb push probe /data/local/tmp/ivbm_01a26d08/probe
adb shell 'chmod 700 /data/local/tmp/ivbm_01a26d08/probe && /data/local/tmp/ivbm_01a26d08/probe 0 init && /data/local/tmp/ivbm_01a26d08/probe 1 init && /data/local/tmp/ivbm_01a26d08/probe 0 verify && /data/local/tmp/ivbm_01a26d08/probe 1 verify'
$ErrorActionPreference='Stop'
foreach($i in 1..8) {
 $order=if ($i % 2) {0,1} else {1,0}
 foreach ($v in $order) {
  $name="r${i}_$v.csv"
  $t=Get-Date -Format o
  $z=adb shell "/data/local/tmp/ivbm_01a26d08/probe $v run" 2>&1
  if ($LASTEXITCODE -ne 0) {$z;exit $LASTEXITCODE}
  $z | Where-Object {$_ -match '^[a-z].*,\d+,'} | Set-Content $name -Encoding ascii
  "$t $name $($z[0]) $(($z|Measure-Object).Count)" | Tee-Object -FilePath runs.log -Append
 }
 adb shell 'dumpsys battery | grep temperature; dumpsys thermalservice | grep "Thermal Status" | head -1' | Tee-Object -FilePath runs.log -Append
}
"$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/<host-tag>/bin/aarch64-linux-android35-clang" -O2 -static -Wall -o steady steady.c
adb push steady /data/local/tmp/ivbm_01a26d08/steady
adb shell 'chmod 700 /data/local/tmp/ivbm_01a26d08/steady && /data/local/tmp/ivbm_01a26d08/steady 0 verify && /data/local/tmp/ivbm_01a26d08/steady 1 verify'
$ErrorActionPreference='Stop'
foreach($i in 1..10) {
 $order=if ($i % 2) {1,0} else {0,1}
 foreach ($v in $order) {
  $name="s${i}_$v.csv"
  $t=Get-Date -Format o
  $z=adb shell "/data/local/tmp/ivbm_01a26d08/steady $v run" 2>&1
  if ($LASTEXITCODE -ne 0) {$z;exit $LASTEXITCODE}
  $z | Where-Object {$_ -match '^[a-z].*,\d+,'} | Set-Content $name -Encoding ascii
  "$t $name $($z[0]) $(($z|Measure-Object).Count)" | Tee-Object -FilePath steady.log -Append
 }
 adb shell 'dumpsys battery | grep temperature; dumpsys thermalservice | grep "Thermal Status" | head -1' | Tee-Object -FilePath steady.log -Append
}
python analyze.py
adb shell '/data/local/tmp/ivbm_01a26d08/probe 1 verify && /data/local/tmp/ivbm_01a26d08/probe 0 verify && /data/local/tmp/ivbm_01a26d08/probe 1 clean && /data/local/tmp/ivbm_01a26d08/probe 0 clean && rm /data/local/tmp/ivbm_01a26d08/steady /data/local/tmp/ivbm_01a26d08/probe && rmdir /data/local/tmp/ivbm_01a26d08 && test ! -e /data/local/tmp/ivbm_01a26d08 && echo CLEAN_OK && sha256sum /proc/isolation/config'
"$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/<host-tag>/bin/aarch64-linux-android35-clang" -O2 -static -Wall -o focus focus.c
adb shell 'mkdir -m 700 /data/local/tmp/ivbm_01a26d08'
adb push focus /data/local/tmp/ivbm_01a26d08/probe
adb shell 'chmod 700 /data/local/tmp/ivbm_01a26d08/probe && /data/local/tmp/ivbm_01a26d08/probe 0 init && /data/local/tmp/ivbm_01a26d08/probe 1 init && /data/local/tmp/ivbm_01a26d08/probe 0 verify && /data/local/tmp/ivbm_01a26d08/probe 1 verify'
adb shell '/data/local/tmp/ivbm_01a26d08/probe 0 run && /data/local/tmp/ivbm_01a26d08/probe 1 run' | Tee-Object -FilePath focus.log
adb shell '/data/local/tmp/ivbm_01a26d08/probe 1 verify && /data/local/tmp/ivbm_01a26d08/probe 0 verify && /data/local/tmp/ivbm_01a26d08/probe 1 clean && /data/local/tmp/ivbm_01a26d08/probe 0 clean && rm /data/local/tmp/ivbm_01a26d08/probe && rmdir /data/local/tmp/ivbm_01a26d08 && test ! -e /data/local/tmp/ivbm_01a26d08 && echo CLEAN_OK && sha256sum /proc/isolation/config && dumpsys battery | grep temperature'
adb shell 'cat /proc/isolation/status' | Set-Content after.txt -Encoding utf8
if ((Get-FileHash before.txt).Hash -eq (Get-FileHash after.txt).Hash) {'STATUS_UNCHANGED'}
python report.py
```
