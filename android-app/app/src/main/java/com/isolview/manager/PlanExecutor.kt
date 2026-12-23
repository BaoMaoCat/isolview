// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import android.annotation.SuppressLint
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

internal enum class PlanOperationKind(private val labelRes: Int) {
    Mount(R.string.exec_mount),
    Umount(R.string.exec_unmount);

    val label: String get() = appText(labelRes)
}

internal enum class ExecutionStepStatus(private val labelRes: Int) {
    Pending(R.string.exec_pending),
    Running(R.string.exec_running),
    Succeeded(R.string.exec_done),
    Skipped(R.string.exec_skipped),
    Failed(R.string.exec_failed);

    val label: String get() = appText(labelRes)
}

internal data class ExecutionStepRecord(
    val id: String,
    val title: String,
    val status: ExecutionStepStatus = ExecutionStepStatus.Pending,
    val summary: String = "",
)

internal data class PlanExecutionReport(
    val operation: PlanOperationKind,
    val planId: String,
    val planName: String,
    val running: Boolean,
    val succeeded: Boolean?,
    val headline: String,
    val steps: List<ExecutionStepRecord>,
    val logs: List<String>,
)

/**
 * Generates deterministic POSIX `sh` scripts for §3 Mount (Steps 0–7) and §4 Umount (Steps 1–3).
 * Step 8 (Mount) and Step 4 (Umount) perform unified readback via [RootDeviceSource.read].
 */
internal object PlanScriptBuilder {
    @SuppressLint("SdCardPath")
    private val safeClearExcluded = setOf(
        "/", "/data", "/data/local", "/data/local/tmp", "/data/media", "/data/media/0",
        "/data/isolation", "/data/isolation/delta", "/mnt", "/mnt/base", "/storage",
        "/storage/emulated", "/storage/emulated/0", "/sdcard", "/system", "/vendor",
        "/apex", "/dev", "/proc", "/sys",
    )

    fun isSafeDeltaPathToClear(path: String): Boolean {
        val clean = normalizePosixPath(path)
        if (!clean.startsWith("/")) return false
        if (clean in safeClearExcluded) return false
        val segments = clean.trim('/').split('/').filter { it.isNotEmpty() }
        if (segments.size < 3) return false
        if (segments.any { it == "." || it == ".." }) return false
        return true
    }

    fun initialMountSteps(): List<ExecutionStepRecord> = listOf(
        ExecutionStepRecord("0", appText(R.string.exec_mount_validate)),
        ExecutionStepRecord("1", appText(R.string.exec_mount_remove_old)),
        ExecutionStepRecord("2", appText(R.string.exec_mount_delta)),
        ExecutionStepRecord("3", appText(R.string.exec_mount_storage)),
        ExecutionStepRecord("4", appText(R.string.exec_mount_register)),
        ExecutionStepRecord("5", appText(R.string.exec_mount_root)),
        ExecutionStepRecord("6", appText(R.string.exec_mount_rollback)),
        ExecutionStepRecord("7", appText(R.string.exec_mount_restart)),
        ExecutionStepRecord("8", appText(R.string.exec_mount_refresh)),
    )

    fun initialUmountSteps(): List<ExecutionStepRecord> = listOf(
        ExecutionStepRecord("1", appText(R.string.exec_unmount_read)),
        ExecutionStepRecord("2", appText(R.string.exec_unmount_stop)),
        ExecutionStepRecord("3", appText(R.string.exec_unmount_clear)),
        ExecutionStepRecord("4", appText(R.string.exec_unmount_verify)),
    )

    // The proc reference is created inside the holder only at step 5.
    private fun hostSource(path: String) =
        if (path.startsWith("/mnt/.rp/")) "/proc/" + path.removePrefix("/mnt/.rp/") else path

    fun bindSourceScript(path: String, create: Boolean): String = buildString {
        val host = hostSource(path)
        appendLine("src=${RootDeviceSource.shellLiteral(host)}")
        appendLine("[ \"\$(id -u)\" = 0 ] || { echo '未获得 Root 权限'; exit 1; }")
        appendLine("export LC_ALL=C")
        appendLine("if reason=\$(stat -L -c %i \"\$src\" 2>&1); then exit 0; fi")
        appendLine("case \"\$reason\" in *'No such file or directory'*) ;; *) echo \"\$reason\"; exit 1 ;; esac")
        if (host != path) {
            appendLine("echo \"\$reason\"; exit 1")
        } else if (!create) {
            appendLine("exit 44")
        } else {
            appendLine("p=\$src")
            appendLine("while [ -n \"\$p\" ]; do")
            appendLine("  [ ! -L \"\$p\" ] || { echo \"路径含符号链接：\$p\"; exit 1; }")
            appendLine("  p=\${p%/*}")
            appendLine("done")
            appendLine("mkdir -p \"\$src\" && [ -d \"\$src\" ]")
        }
    }

    // Android can overlay the manager's /data/user with a package-limited tmpfs.
    fun isApkRule(bind: LiveBind) = bind.source == "/data/app" && bind.destination == "/data/app"

    private val selectiveDevSubs = listOf("pts", "blkio", "cpuctl", "cpuset", "binderfs")

    fun systemPassthroughRule(bind: LiveBind): String? {
        if (bind.source != bind.destination) return null
        return when (bind.destination) {
            "/linkerconfig" -> "pt=/linkerconfig:ro+reval"
            "/data/fonts" -> "pt=/data/fonts:ro+rmmap+reval"
            "/apex" -> "pt=/apex:ro+xmnt+rmmap+reval"
            "/dev" -> "pt=/dev:dev+wl+reval"
            else -> null
        }
    }

    fun systemPassthroughRoots(binds: List<LiveBind>): List<String> =
        binds.filter { systemPassthroughRule(it) != null }.map { normalizePosixPath(it.destination) }.distinct()

    fun effectiveLiveBinds(mounts: PlanMounts): List<LiveBind> = mounts.liveBinds.filterNot { bind ->
        (mounts.replaceApkBind && isApkRule(bind)) ||
        (mounts.replaceSystemPassthrough && (systemPassthroughRule(bind) != null || bind.destination == "/proc/sys/kernel/random/boot_id"))
    }

    fun selectiveDevSubDestinations(mounts: PlanMounts): Set<String> =
        if (mounts.replaceSystemPassthrough && mounts.liveBinds.any { it.source == "/dev" && it.destination == "/dev" }) {
            selectiveDevSubs.mapTo(linkedSetOf()) { "/dev/$it" }
        } else {
            emptySet()
        }

    fun privateMirror(bind: LiveBind): String? = when (bind.source to bind.destination) {
        "/data/user/0" to "/data/data", "/data/user/0" to "/data/user/0" -> "/data_mirror/data_ce/null/0"
        "/data/user_de/0" to "/data/user_de/0" -> "/data_mirror/data_de/null/0"
        else -> null
    }

    private const val STORAGE = "/data/adb/isolview/isolview-storage"

    fun buildMountScript(plan: AssemblyPlan, named: Boolean = false, preflightOnly: Boolean = false): String {
        val p = plan.normalized()
        val q = RootDeviceSource::shellLiteral
        val orderedInstances = p.mounts.physicalInstances.sortedBy { if (it.targetSubpath.isEmpty()) 0 else 1 }
        val requireServelist = p.mounts.instances.any { it.useServelist } || p.mounts.overrides.isNotEmpty()
        val storageFaces = p.mounts.storageFaces.ifEmpty { listOf("data", "obb", "media") }
        val innerScript = buildNsenterInnerScript(p, orderedInstances, storageFaces, named)

        return buildString {
            appendLine("#!/system/bin/sh")
            appendCommonHelpers(named)

            if (!named) {
                appendLine("BG=''")
                appendLine("INUM=''")
                appendLine("ROLLBACK_ARMED=0")
                appendLine("rollback_on_exit() {")
                appendLine("  _exit_rc=\$?")
                appendLine("  if [ \"\$ROLLBACK_ARMED\" = '1' ]; then")
                appendLine("    ROLLBACK_ARMED=0")
                appendLine("    step_run 6")
                appendLine("    if [ -n \"\$INUM\" ]; then")
                appendLine("      echo \"rollback: force tearing down view !\$INUM\"")
                appendLine("      printf '!%s\\n' \"\$INUM\" > /proc/isolation/ns 2>/dev/null || printf '!0\\n' > /proc/isolation/ns 2>/dev/null || true")
                appendLine("    else")
                appendLine("      printf '!0\\n' > /proc/isolation/ns 2>/dev/null || true")
                appendLine("    fi")
                appendLine("    printf '#BASELINE\\n' > /proc/isolation/config 2>/dev/null || true")
                appendLine("    [ ! -e /proc/isolation/uts ] || printf '!\\n' > /proc/isolation/uts 2>/dev/null || true")
                appendLine("    [ ! -e /proc/isolation/proj ] || printf '!\\n' > /proc/isolation/proj 2>/dev/null || true")
                appendLine("    if [ -n \"\$BG\" ]; then")
                appendLine("      echo \"rollback: killing holder pid=\$BG\"")
                appendLine("      kill -9 \"\$BG\" 2>/dev/null || true")
                appendLine("    fi")
                appendLine("    rm -f /data/local/tmp/.isolview_holder.pid 2>/dev/null || true")
                appendLine("    step_ok 6 '已强拆半成品视图并清理 holder 进程（保留本地配置与写层数据）'")
                appendLine("  fi")
                appendLine("  exit \$_exit_rc")
                appendLine("}")
                appendLine("trap 'rollback_on_exit' EXIT")
                appendLine("trap 'exit 130' INT TERM")
            } else with(NamedAssembly) { begin(p) }
            // ===== Step 0: Read-only Preflight =====
            appendLine("step_run 0")
            if (!named) appendLine("[ ! -e /proc/isolation/views ] || step_abort 0 '设备支持独立视图，拒绝全局操作'")
            appendLine("[ \"\$(id -u)\" = '0' ] || step_abort 0 '未获得 root 权限'")
            if (named) appendLine("[ -x $STORAGE ] && [ -c /dev/fuse ] || step_abort 0 '独立存储服务或 /dev/fuse 不可用'")
            val policyPort = if (named) "/proc/isolation/views" else "/proc/isolation/config"
            appendLine("for node in $policyPort /proc/isolation/ns /proc/isolation/status; do")
            appendLine("  [ -e \"\$node\" ] || step_abort 0 \"缺少内核节点：\$node\"")
            appendLine("done")
            appendLine("[ -r /proc/isolation/status ] || step_abort 0 '/proc/isolation/status 不可读'")
            if (!named) {
                if (p.policy.uts.enabled) {
                    appendLine("[ -e /proc/isolation/uts ] || step_abort 0 '缺少内核节点：/proc/isolation/uts'")
                }
                if (p.policy.projectIds.isNotEmpty()) {
                    appendLine("[ -e /proc/isolation/proj ] || step_abort 0 '缺少内核节点：/proc/isolation/proj'")
                }

            }
            appendLine("BASE_IMG=${q(p.base.imagePath)}")
            appendLine("BASE_MP=${q(p.base.mountPoint)}")
            if (p.mounts.virtualBaseImage.isNotBlank() && p.mounts.virtualBaseMountPoint.isNotBlank()) {
                appendLine("VBASE_IMG=${q(p.mounts.virtualBaseImage)}")
                appendLine("VBASE_MP=${q(p.mounts.virtualBaseMountPoint)}")
                appendLine("[ -f \"\$VBASE_IMG\" ] || step_abort 0 \"缺少虚拟基础镜像：\$VBASE_IMG\"")
            }
            if (!named) appendLine("BASELINE=${q(p.policy.baselinePath)}")
            appendLine("MNTINFO=${q(p.mounts.mntinfo)}")
            appendLine("SERVELIST=${q(if (named && !requireServelist) "" else p.mounts.servelist)}")
            appendLine("DELTA=${q(p.delta.directory)}")
            appendLine("DELTA_CTX=${q(p.delta.selinuxContext)}")

            for (bind in p.mounts.liveBinds) {
                if (privateMirror(bind) != null || isApkRule(bind)) continue
                val host = hostSource(bind.source)
                val message = q("挂载源检查失败：$host → ${bind.destination}")
                appendLine("if ! reason=\$(stat -L -c %i ${q(host)} 2>&1); then")
                appendLine("  step_abort 0 $message\"：\$reason\"")
                appendLine("fi")
            }
            appendLine("[ -f \"\$BASE_IMG\" ] || step_abort 0 \"缺少基础镜像：\$BASE_IMG\"")
            if (!named) appendLine("[ -f \"\$BASELINE\" ] || step_abort 0 \"缺少基线文件：\$BASELINE\"")
            appendLine("[ -f \"\$MNTINFO\" ] || step_abort 0 \"缺少 mountinfo 表：\$MNTINFO\"")
            if (requireServelist) {
                appendLine("[ -f \"\$SERVELIST\" ] || step_abort 0 \"缺少 servelist 表：\$SERVELIST\"")
            }
            for (inst in p.mounts.instances) {
                appendLine("[ -f ${q(inst.nodes)} ] || step_abort 0 ${q("缺少 T0 节点表 (${inst.scope})：${inst.nodes}")}")
            }

            if (p.base.expectedMd5.isNotBlank()) {
                appendLine("echo 'verifying base.erofs md5...'")
                appendLine("ACTUAL_MD5=\$(md5sum \"\$BASE_IMG\" 2>/dev/null | awk '{print tolower(\$1)}')")
                appendLine("[ \"\$ACTUAL_MD5\" = ${q(p.base.expectedMd5.lowercase())} ] || step_abort 0 \"base 镜像 MD5 不匹配（实际：\${ACTUAL_MD5:-无法计算}）\"")
            }

            appendLine("[ -r /data/system/packages.list ] || step_abort 0 '无法读取 /data/system/packages.list'")
            appendLine("PKG_UID_PAIRS=''")
            appendLine("UNIQUE_UIDS=''")
            for (target in p.policy.targets) {
                val pkgLit = q(target.packageName)
                appendLine("_uid=\$(awk -v p=$pkgLit '\$1 == p { print \$2; exit }' /data/system/packages.list)")
                appendLine("case \"\$_uid\" in ''|*[!0-9]*) step_abort 0 ${q("目标应用未安装或无法解析 UID：${target.packageName}")} ;; esac")
                appendLine("PKG_UID_PAIRS=\"\$PKG_UID_PAIRS ${target.packageName}:\$_uid\"")
                appendLine("case \" \$UNIQUE_UIDS \" in *\" \$_uid \"*) ;; *) UNIQUE_UIDS=\"\$UNIQUE_UIDS \$_uid\" ;; esac")
            }
            appendLine("echo \"resolved pkg:uid = \$PKG_UID_PAIRS\"")
            appendLine("APK_DIRS=''")
            if (!p.mounts.replaceApkBind && p.mounts.liveBinds.any(::isApkRule)) {
                // Resolve before teardown while PackageManager and the original filesystem are available.
                appendLine("for pair in \$PKG_UID_PAIRS; do")
                appendLine("  pkg=\${pair%%:*}")
                appendLine("  paths=\$(cmd package path --user 0 \"\$pkg\") || step_abort 0 \"无法查询安装路径：\$pkg\"")
                appendLine("  apk=\$(printf '%s\\n' \"\$paths\" | sed -n '1s/^package://p')")
                appendLine("  [ -f \"\$apk\" ] || step_abort 0 \"安装文件不存在：\$pkg \$apk\"")
                appendLine("  case \"\$apk\" in /data/app/*/base.apk) ;; /data/app/*) step_abort 0 \"不支持的安装路径：\$apk\" ;; *) continue ;; esac")
                appendLine("  dir=\${apk%/*}")
                appendLine("  case \"\${dir##*/}\" in \"\$pkg\"-*) ;; *) step_abort 0 \"安装目录与包名不符：\$dir\" ;; esac")
                appendLine("  case \"\$dir\" in *[!a-zA-Z0-9_./~=+-]*|*/../*|*/./*) step_abort 0 \"无效安装目录：\$dir\" ;; esac")
                appendLine("  APK_DIRS=\"\$APK_DIRS \$dir\"")
                appendLine("done")
            }
            for (mirror in p.mounts.liveBinds.mapNotNull(::privateMirror).distinct()) {
                appendLine("for pair in \$PKG_UID_PAIRS; do")
                appendLine("  src=$mirror/\${pair%%:*}")
                appendLine("  [ -d \"\$src\" ] && [ ! -L \"\$src\" ] && [ \"\$(bb_stat -c %u \"\$src\")\" = \"\${pair##*:}\" ] || step_abort 0 \"私有目录缺失或 UID 不符：\$src\"")
                appendLine("done")
            }
            if (!named) {
                appendLine("BL_BYTES=\$(wc -c < \"\$BASELINE\" 2>/dev/null | tr -d ' ')")
                appendLine("[ \"\${BL_BYTES:-0}\" -lt 15500 ] || step_abort 0 \"baseline 文件过大（\${BL_BYTES} 字节），超出 16KiB 策略上限\"")
            }
            appendLine("step_ok 0 ${q("通过（${p.policy.targets.size} 个目标包，${p.mounts.instances.size} 张节点表齐全）")}")

            if (preflightOnly) return@buildString

            if (!named) {
                // ===== Step 1: Tear down old views (!0) =====
                appendLine("step_run 1")
                appendLine("OLD_INUMS=\$(awk '\$1 == \"V\" { print \$2 }' /proc/isolation/status 2>/dev/null | tr '\\n' ' ')")
                appendLine("if ! printf '!0\\n' > /proc/isolation/ns; then")
                appendLine("  step_abort 1 '写入 !0 到 /proc/isolation/ns 失败'")
                appendLine("fi")
                appendLine("cleanup_holders \"\$OLD_INUMS\"")
                appendLine("step_ok 1 '已拆除旧视图 (!0)'")
            } else with(NamedAssembly) { define(p) }
            // ===== Step 2: Prepare delta skeleton (§3 Step 2 & §7.2 hygiene) =====
            appendLine("step_run 2")
            if (named) {
                appendLine("mkdir -p \"\$DELTA\" && chmod 0777 \"\$DELTA\" || step_abort 2 '准备写层失败'")
            } else {
                val deltaDirs = listOf(
                    "\"\$DELTA\"",
                    "\"\$DELTA/storage\"",
                    "\"\$DELTA/storage/emulated\"",
                    "\"\$DELTA/storage/emulated/0/Android\"",
                )
                val faceDirs = (listOf("data", "obb", "media") + storageFaces).distinct()
                val faceDirExprs = faceDirs.map { "\"\$DELTA/storage/emulated/0/Android/$it\"" }
                appendLine("mkdir -p ${faceDirExprs.joinToString(" ")} || step_abort 2 '创建 delta 目录骨架失败'")
                appendLine("chmod 0777 ${deltaDirs.joinToString(" ")} || step_abort 2 '设置 delta 父链 0777 权限失败'")
                appendLine("chmod 2775 \"\$DELTA/storage/emulated/0\" || step_abort 2 '设置 storage/emulated/0 2775 权限失败'")
                appendLine("chown 1023:1023 \"\$DELTA/storage/emulated/0\" || step_abort 2 '设置 storage/emulated/0 属主失败'")
                appendLine("chmod 2771 ${faceDirExprs.joinToString(" ")} || step_abort 2 '设置 Android/{data,obb,media} 2771 权限失败'")
            }
            // §7.2: Ensure no stale artifacts exist under $DELTA/data/adb or $DELTA/data/local/tmp
            if (!named) appendLine("rm -rf \"\$DELTA/data/adb\" \"\$DELTA/data/local/tmp\" 2>/dev/null || true")
            appendLine("chcon -R \"\$DELTA_CTX\" \"\$DELTA\" || step_abort 2 \"chcon -R \$DELTA_CTX 失败\"")
            appendLine("step_ok 2 ${q("写层就绪（${p.delta.directory}）")}")

            if (named) {
                appendLine("step_skip 3 '独立存储将在视图内装配'")
            } else {
                // ===== Step 3: Calibrate target f2fs directories =====
                appendLine("step_run 3")
                appendLine("for pair in \$PKG_UID_PAIRS; do")
                appendLine("  pkg=\${pair%%:*}")
                appendLine("  uid=\${pair##*:}")
                appendLine("  R=\"/data/media/0/Android/data/\$pkg\"")
                appendLine("  if [ ! -d \"\$R\" ]; then")
                appendLine("    mkdir -p \"\$R\" || step_abort 3 \"创建 \$R 失败\"")
                appendLine("  fi")
                appendLine("  owner=\$(bb_stat -c %u \"\$R\" 2>/dev/null || echo '')")
                appendLine("  if [ \"\$owner\" = '0' ]; then")
                appendLine("    chown \"\$uid:1078\" \"\$R\" || step_abort 3 \"chown \$uid:1078 \$R 失败\"")
                appendLine("    chmod 2770 \"\$R\" || step_abort 3 \"chmod 2770 \$R 失败\"")
                appendLine("    restorecon -R \"\$R\" 2>/dev/null || echo \"warn: restorecon \$R returned non-zero\"")
                appendLine("  fi")
                appendLine("  echo \"ensured f2fs dir \$pkg -> \$(bb_stat -c '%a %u:%g' \"\$R\" 2>/dev/null || echo ok)\"")
                appendLine("done")
                appendLine("step_ok 3 ${q("已校准 ${p.policy.targets.size} 个目标包外置目录")}")

            }
            // ===== Step 4: Spawn holder + register ns + load kernel policy =====
            appendLine("step_run 4")
            if (!named) appendLine("ROLLBACK_ARMED=1")
            appendLine("HOST_INUM=\$(bb_stat -Lc %i /proc/self/ns/mnt 2>/dev/null) || step_abort 4 '无法读取宿主命名空间'")
            val holderSeconds = if (named) 2147483647 else 86400
            appendLine("unshare -m sh -c 'exec sleep $holderSeconds </dev/null >/dev/null 2>&1' </dev/null >/dev/null 2>&1 &")
            appendLine("BG=\$!")
            appendLine("[ -n \"\$BG\" ] && kill -0 \"\$BG\" 2>/dev/null || step_abort 4 '启动 unshare holder 进程失败'")
            appendLine("_wait=0")
            appendLine("while [ \$_wait -lt 30 ]; do")
            appendLine("  INUM=\$(bb_stat -Lc %i \"/proc/\$BG/ns/mnt\" 2>/dev/null || true)")
            appendLine("  if [ -n \"\$INUM\" ] && [ \"\$INUM\" != \"\$HOST_INUM\" ]; then break; fi")
            appendLine("  sleep 0.1 2>/dev/null || sleep 1")
            appendLine("  _wait=\$((_wait + 1))")
            appendLine("done")
            appendLine("case \"\$INUM\" in ''|*[!0-9]*) step_abort 4 '无法解析 holder mnt ns_inum' ;; esac")
            appendLine("[ \"\$INUM\" != \"\$HOST_INUM\" ] || step_abort 4 'holder 未能脱离宿主 mnt 命名空间'")
            if (named) appendLine("START=\$(awk '{print \$22}' /proc/\$BG/stat) && [ -n \"\$START\" ] || step_abort 4 'holder 已退出'")
            appendLine("echo \"holder pid=\$BG ns_inum=\$INUM\"")
            if (!named) appendLine("nsenter -t \"\$BG\" -m -- sh -c 'printf \"self\\n\" > /proc/isolation/ns' || step_abort 4 '写入 self 到 /proc/isolation/ns 注册失败'")

            if (!named) {
                appendLine("mkdir -p /data/isolation || step_abort 4 '创建 /data/isolation 失败'")
                appendLine(": > /data/isolation/targets || step_abort 4 '创建 /data/isolation/targets 失败'")
                appendLine("EXPECTED_UID_CNT=0")
                appendLine("for u in \$UNIQUE_UIDS; do")
                appendLine("  printf '%s %s\\n' \"\$u\" \"\$INUM\" >> /data/isolation/targets || step_abort 4 '写入 /data/isolation/targets 失败'")
                appendLine("  EXPECTED_UID_CNT=\$((EXPECTED_UID_CNT + 1))")
                appendLine("done")

                appendLine("CLI_BIN=''")
                appendLine("for c in /data/local/tmp/isolation_cli /data/isolation/isolation_cli /data/adb/ksu/bin/isolation_cli; do")
                appendLine("  if [ -x \"\$c\" ]; then CLI_BIN=\"\$c\"; break; fi")
                appendLine("done")
                appendLine("if [ -n \"\$CLI_BIN\" ]; then")
                appendLine("  \"\$CLI_BIN\" load /data/isolation/targets \"\$BASELINE\" /proc/isolation/config >/dev/null || step_abort 4 'isolation_cli load 执行失败'")
                appendLine("else")
                appendLine("  { cat /data/isolation/targets; printf '#BASELINE\\n'; cat \"\$BASELINE\"; } > /proc/isolation/config || step_abort 4 '写入 /proc/isolation/config 失败'")
                appendLine("fi")
                appendLine("LOADED_TARGETS=\$(awk '\$1 == \"cfg_targets\" { print \$2; exit }' /proc/isolation/status 2>/dev/null)")
                appendLine("if [ \"\$LOADED_TARGETS\" != \"\$EXPECTED_UID_CNT\" ]; then")
                appendLine("  { cat /data/isolation/targets; printf '#BASELINE\\n'; cat \"\$BASELINE\"; } > /proc/isolation/config || step_abort 4 '直写 /proc/isolation/config 校验失败'")
                appendLine("  LOADED_TARGETS=\$(awk '\$1 == \"cfg_targets\" { print \$2; exit }' /proc/isolation/status 2>/dev/null)")
                appendLine("  [ \"\$LOADED_TARGETS\" = \"\$EXPECTED_UID_CNT\" ] || step_abort 4 \"内核策略目标数校验失败（期望 \$EXPECTED_UID_CNT，实读 \${LOADED_TARGETS:-0}）\"")
                appendLine("fi")

                if (p.policy.uts.enabled) {
                    if (p.policy.uts.version.isNotBlank()) {
                        appendLine("printf '%s\\n%s\\n' ${q(p.policy.uts.release)} ${q(p.policy.uts.version)} > /proc/isolation/uts || step_abort 4 '写入 /proc/isolation/uts 失败'")
                    } else {
                        appendLine("printf '%s\\n' ${q(p.policy.uts.release)} > /proc/isolation/uts || step_abort 4 '写入 /proc/isolation/uts 失败'")
                    }
                } else {
                    appendLine("[ ! -e /proc/isolation/uts ] || printf '!\\n' > /proc/isolation/uts 2>/dev/null || true")
                }

                if (p.policy.projectIds.isNotEmpty()) {
                    val idsPayload = p.policy.projectIds.joinToString("\n") + "\n"
                    appendLine("printf '%s' ${q(idsPayload)} > /proc/isolation/proj || step_abort 4 '写入 /proc/isolation/proj 失败'")
                } else {
                    appendLine("[ ! -e /proc/isolation/proj ] || printf '!\\n' > /proc/isolation/proj 2>/dev/null || true")
                }
                appendLine("step_ok 4 \"已注册视图 \$INUM（写入 \$EXPECTED_UID_CNT 个 UID 策略）\"")
            } else with(NamedAssembly) { record() }
            // ===== Step 5: Single-block nsenter view assembly + move + host mountinfo verification =====
            appendLine("step_run 5")
            appendLine("if ! nsenter -t \"\$BG\" -m -- sh -c ${q(innerScript)} isolview \"\$PKG_UID_PAIRS\" \"\$APK_DIRS\"; then")
            appendLine("  step_abort 5 '单块 nsenter 视图装配或 move 执行失败'")
            appendLine("fi")
            // Verify on HOST real /proc/$BG/mountinfo (immune to serve_list.txt I /proc/self/mountinfo replay inside view!)
            appendLine("[ -r \"/proc/\$BG/mountinfo\" ] || step_abort 5 \"无法从宿主读取 /proc/\$BG/mountinfo\"")
            appendLine("isol_cnt=\$(awk '\$0 ~ / - isolview / { c++ } END { print c+0 }' \"/proc/\$BG/mountinfo\" 2>/dev/null)")
            appendLine("root_isol=\$(awk '\$5 == \"/\" && \$0 ~ / - isolview / { ok=1 } END { print ok+0 }' \"/proc/\$BG/mountinfo\" 2>/dev/null)")
            appendLine("echo \"host verified /proc/\$BG/mountinfo: isolview mounts=\$isol_cnt (want ${orderedInstances.size}) root_isol=\$root_isol\"")
            appendLine("[ \"\$isol_cnt\" = '${orderedInstances.size}' ] || step_abort 5 \"isolview 实例挂载数不符（实测 \$isol_cnt，期望 ${orderedInstances.size}）\"")
            appendLine("[ \"\$root_isol\" = '1' ] || step_abort 5 '视图根 / 文件系统不是 isolview'")

            if (named) appendLine($$"""
                awk '
                  ($5=="/" || $5=="/storage") && / - isolview / { parent[$1]=1 }
                  $5=="/storage/emulated" && $4=="/" && / - fuse(\.[^ ]+)? / { mounted[$2]++ }
                  END { for (p in parent) count+=mounted[p]; exit (count!=1) }
                ' "/proc/$BG/mountinfo" || step_abort 5 '独立 FUSE 挂载缺失或重叠'
            """.trimIndent())

            // Validate the holder before binding any UID. App namespaces may
            // replace these three staging trees with their own Zygote mounts.
            if (named && p.mounts.mergeDataStorage && p.mounts.liveBinds.any { privateMirror(it) != null }) {
                appendLine($$"""
                    awk '
                      $5=="/" && / - isolview / { root=$1 }
                      $4=="/.isolview-apps" && / - tmpfs / {
                        parent[$5]=$2
                        count[$5]++
                      }
                      END {
                        n=split("/data/data /data/user/0 /data/user_de/0", dirs, " ")
                        for (i=1;i<=n;i++)
                          if (!root || count[dirs[i]]!=1 || parent[dirs[i]]!=root) exit 1
                      }' "/proc/$BG/mountinfo" || step_abort 5 '私有目录模板挂载缺失、重叠或不属于视图根'
                """.trimIndent())
            }

            if (p.mounts.mergeStatic) {
                val scopes = p.mounts.mergedScopes.joinToString(" ")
                appendLine($$"""
                    awk -v ns="$INUM" -v scopes="$$scopes" '
                      $1=="V" { active=($2==ns); if (active) refs=$4; next }
                      active && $1=="I" { if ($3 in dev) dup=1; dev[$3]=$2; seen[$2]=1; rows++ }
                      END {
                        n=split(scopes,a," ")
                        for (i=1;i<=n;i++) if (dev[a[i]]!=dev["/"]) exit 1
                        if (("/proc" in dev) && dev["/proc"]==dev["/"] && (!dev["/data"] || !dev["/storage"])) exit 1
                        for (d in seen) count++
                        if (dup || !dev["/"] || refs!=$${orderedInstances.size} || count!=refs || rows!=$${p.mounts.instances.size}) exit 1
                      }' /proc/isolation/status || step_abort 5 '合并区域归属或挂载引用回读不符'
                """.trimIndent())
            }

            if (!named) {
                appendLine("ROLLBACK_ARMED=0")
                appendLine("printf '%s %s\\n' \"\$BG\" \"\$INUM\" > /data/local/tmp/.isolview_holder.pid 2>/dev/null || true")
            } else with(NamedAssembly) { bind() }
            appendLine("step_ok 5 ${q("视图即根装配完成（${orderedInstances.size} 个实例已就位）")}")
            appendLine("step_skip 6 '装配成功，无需回滚'")

            // ===== Step 7: Optional force-stop target apps =====
            if (p.options.stopAfterMount) {
                appendLine("step_run 7")
                for (target in p.policy.targets) {
                    appendLine("am force-stop ${q(target.packageName)} >/dev/null 2>&1 || echo ${q("warn: am force-stop ${target.packageName} 非 0 退出（不阻断）")}")
                }
                appendLine("step_ok 7 ${q("已重启/停止 ${p.policy.targets.size} 个目标应用，下次启动自动切入视图")}")
            } else {
                appendLine("step_skip 7 '视图未勾选装配后停止目标应用'")
            }
            appendLine("exit 0")
        }
    }

    private fun buildNsenterInnerScript(
        plan: AssemblyPlan,
        orderedInstances: List<PlanInstance>,
        storageFaces: List<String>,
        named: Boolean,
    ): String {
        val q = RootDeviceSource::shellLiteral
        return buildString {
            appendCommonHelpers(named)
            appendLine("ck() {")
            appendLine("  _n=\$1; shift")
            appendLine("  _out=\$(\"\$@\" 2>&1); _r=\$?")
            appendLine("  echo \"\$_n rc=\$_r\"")
            appendLine("  if [ \$_r -ne 0 ]; then")
            appendLine("    _reason=\$(printf '%s' \"\$_out\" | tr '\\n\\r' '  ')")
            appendLine("    step_abort 5 \"\$*：\${_reason:-退出码 \$_r}\"")
            appendLine("  fi")
            appendLine("}")
            appendLine("BASE_IMG=${q(plan.base.imagePath)}")
            appendLine("BASE_MP=${q(plan.base.mountPoint)}")
            appendLine("ck make_rprivate bb_mount --make-rprivate /")
            appendLine("mkdir -p \"\$BASE_MP\" /mnt/.rp /mnt/.new /mnt/.live")
            appendLine("if ! awk -v mp=\"\$BASE_MP\" '\$2 == mp { found=1 } END { exit !found }' /proc/self/mounts; then")
            appendLine("  ck base_loop bb_mount -o ro,loop \"\$BASE_IMG\" \"\$BASE_MP\"")
            appendLine("fi")
            val hasVirtualBase = plan.mounts.virtualBaseImage.isNotBlank() && plan.mounts.virtualBaseMountPoint.isNotBlank()
            if (hasVirtualBase) {
                appendLine("VBASE_IMG=${q(plan.mounts.virtualBaseImage)}")
                appendLine("VBASE_MP=${q(plan.mounts.virtualBaseMountPoint)}")
                appendLine("mkdir -p \"\$VBASE_MP\"")
                appendLine("if ! awk -v mp=\"\$VBASE_MP\" '\$2 == mp { found=1 } END { exit !found }' /proc/self/mounts; then")
                appendLine("  ck vbase_loop bb_mount -o ro,loop \"\$VBASE_IMG\" \"\$VBASE_MP\"")
                appendLine("fi")
            }
            appendLine("ck proc_rp bb_mount --bind /proc /mnt/.rp")
            appendLine("ck live_ref bb_mount --bind / /mnt/.live")

            for ((idx, inst) in orderedInstances.withIndex()) {
                val targetMountPoint = if (inst.targetSubpath.isEmpty()) "/mnt/.new" else "/mnt/.new${inst.targetSubpath}"
                if (inst.targetSubpath.isNotEmpty()) {
                    appendLine("mkdir -p ${q(targetMountPoint)}")
                }
                val opts = buildList {
                    if (named) add("view=${plan.id}")
                    add("nodes=${inst.nodes}")
                    add("scope=${inst.scope}")
                    if (!named) add("base=${plan.base.mountPoint}")
                    if (!named) add("delta=${plan.delta.directory}")
                    if (inst.live.isNotBlank()) add("live=${inst.live}")
                    val regions = if (inst.scope == "/") plan.mounts.rootRegions else emptyList()
                    for (region in regions) add("region=${region.scope}:${region.nodes}")
                    if (hasVirtualBase) {
                        for (region in regions) {
                            if (region.scope == "/proc" || region.scope == "/sys") {
                                add("region_base=${region.scope}:${plan.mounts.virtualBaseMountPoint}")
                            }
                        }
                    }
                    if (inst.scope == "/" && plan.mounts.replaceApkBind) {
                        for (target in plan.policy.targets) add("apk_pkg=${target.packageName}")
                    }
                    if (inst.scope == "/" && plan.mounts.replaceSystemPassthrough) {
                        for (bind in plan.mounts.liveBinds) {
                            systemPassthroughRule(bind)?.let(::add)
                        }
                        for (hide in plan.mounts.ptHides) {
                            add("pt_hide=$hide")
                        }
                    }
                    if (inst.scope == "/") {
                        if (plan.policy.uts.enabled && plan.policy.uts.release.isNotBlank()) {
                            add("uts_release=${plan.policy.uts.release}")
                            if (plan.policy.uts.version.isNotBlank()) {
                                add("uts_version=${plan.policy.uts.version}")
                            }
                        }
                        if (plan.mounts.bootId.isNotBlank()) {
                            add("boot_id=${plan.mounts.bootId}")
                        }
                        if (plan.mounts.dyn.enabled) {
                            val d = plan.mounts.dyn
                            add("dyn=1")
                            if (d.memTotalMb > 0) add("dyn_mem_mb=${d.memTotalMb}")
                            if (d.uptimeOffSec != 0) add("dyn_uptime_off=${d.uptimeOffSec}")
                            if (d.battCap > 0) add("dyn_batt_cap=${d.battCap}")
                            if (d.tempOffMc != 0) add("dyn_temp_off=${d.tempOffMc}")
                            if (d.gpuBias > 0) add("dyn_gpu_bias=${d.gpuBias}")
                        }
                        if (plan.mounts.space.enabled && plan.mounts.space.totalMb > 0) {
                            val s = plan.mounts.space
                            add("space_mb=${s.totalMb}")
                            if (s.baseMb > 0) add("space_base_mb=${s.baseMb}")
                            add("space_rsv_mb=${s.rsvMb}")
                            if (s.enforce) add("space_enforce=1")
                            if (s.clampPhys) add("space_clamp_phys=1")
                        }
                    }
                    val needsServelist = inst.useServelist || regions.any { it.useServelist } || plan.mounts.overrides.any {
                        val owner = BaselineRepository.matchingInstance(plan.mounts.instances, it.targetPath)
                        owner == inst || owner in regions
                    }
                    if (!named && needsServelist && plan.mounts.servelist.isNotBlank()) add("servelist=${plan.mounts.servelist}")
                    if (!named && plan.mounts.mntinfo.isNotBlank()) add("mntinfo=${plan.mounts.mntinfo}")
                }.joinToString(",")
                val tag = "isolview_${idx}_${inst.scope.trim('/').ifEmpty { "root" }.replace('/', '_')}"
                appendLine("ck ${q(tag)} mount -t isolview -o ${q(opts)} none ${q(targetMountPoint)}")
            }

            // Non-recursive binds of this root share only empty mount points, never app data.
            val privateBinds = plan.mounts.liveBinds.filter { privateMirror(it) != null }
            if (privateBinds.isNotEmpty()) {
                appendLine("pairs=\$1")
                appendLine("stage=/mnt/.isolview-apps")
                appendLine("ck stage_dir bb_mkdir -p \"\$stage\"")
                appendLine("[ ! -L \"\$stage\" ] && [ \"\$(bb_stat -c %u \"\$stage\")\" = 0 ] || exit 1")
                appendLine("ck stage_mode chmod 0711 \"\$stage\"")
                appendLine("ck stage_label chcon u:object_r:system_data_file:s0 \"\$stage\"")
                appendLine("for pair in \$pairs; do")
                appendLine("  slot=\$stage/\${pair%%:*}")
                appendLine("  [ ! -L \"\$slot\" ] || exit 1")
                appendLine("  ck stage_slot bb_mkdir -p -m 000 \"\$slot\"")
                appendLine("done")
            }

            for ((idx, bind) in plan.mounts.liveBinds.withIndex()) {
                if (plan.mounts.replaceSystemPassthrough &&
                    (systemPassthroughRule(bind) != null || bind.destination == "/proc/sys/kernel/random/boot_id")) {
                    if (bind.source == "/dev" && bind.destination == "/dev") {
                        appendLine("if [ ! -d '/mnt/.new/dev' ]; then ck mkdir_dev mkdir -p '/mnt/.new/dev'; fi")
                        for (sub in selectiveDevSubs) {
                            appendLine("if [ -d '/dev/$sub' ]; then [ ! -d '/mnt/.new/dev/$sub' ] && ck mkdir_dev_sub mkdir -p '/mnt/.new/dev/$sub'; ck 'dev_$sub' bb_mount --bind '/dev/$sub' '/mnt/.new/dev/$sub'; fi")
                        }
                    }
                    continue
                }
                val flag = if (bind.mode == "bind") "--bind" else "--rbind"
                val dstInView = "/mnt/.new${bind.destination}"
                val tag = "live_${idx}_${bind.destination.trim('/').ifEmpty { "root" }.replace('/', '_')}"
                appendLine("if [ -d ${q(bind.source)} ] && [ ! -d ${q(dstInView)} ]; then ck mkdir_dst mkdir -p ${q(dstInView)}; fi")
                val mirror = privateMirror(bind)
                if (isApkRule(bind)) {
                    if (plan.mounts.replaceApkBind) continue
                    // Preserve the randomized path and all splits without importing other packages.
                    appendLine("apk_stage=/mnt/.isolview-apks")
                    appendLine("ck apk_stage bb_mkdir -p \"\$apk_stage\"")
                    appendLine("[ ! -L \"\$apk_stage\" ] && [ \"\$(bb_stat -c %u \"\$apk_stage\")\" = 0 ] || exit 1")
                    appendLine("ck apk_mode chmod 0711 \"\$apk_stage\"")
                    appendLine("ck apk_label chcon u:object_r:apk_data_file:s0 \"\$apk_stage\"")
                    appendLine("ck apk_root bb_mount --bind \"\$apk_stage\" /mnt/.new/data/app")
                    appendLine("for dir in \$2; do")
                    appendLine("  dst=/mnt/.new\$dir")
                    appendLine("  ck apk_slot bb_mkdir -p \"\$dst\"")
                    appendLine("  ck apk_parent chcon u:object_r:apk_data_file:s0 \"\${dst%/*}\"")
                    appendLine("  ck apk_bind bb_mount --bind \"\$dir\" \"\$dst\"")
                    appendLine("  ident=\$(bb_stat -c %d:%i \"\$dir/base.apk\") || exit 1")
                    appendLine("  [ \"\$(bb_stat -c %d:%i \"\$dst/base.apk\")\" = \"\$ident\" ] || step_abort 5 \"安装文件校验失败：\$dir\"")
                    appendLine("done")
                } else if (mirror == null) {
                    appendLine("ck ${q(tag)} bb_mount $flag ${q(bind.source)} ${q(dstInView)}")
                } else {
                    appendLine("ck ${q(tag)} bb_mount --bind \"\$stage\" ${q(dstInView)}")
                    appendLine("for pair in \$pairs; do")
                    appendLine("  pkg=\${pair%%:*}")
                    appendLine("  ck \"private_\$pkg\" bb_mount --bind \"$mirror/\$pkg\" \"$dstInView/\$pkg\"")
                    appendLine("done")
                }
            }

            if (named) {
                appendLine("ck storage $STORAGE mount ${q(plan.id)} /mnt/.new/storage/emulated \"\$1\"")
                appendLine("for pair in \$1; do")
                appendLine("  ck storage_pkg test -d \"/mnt/.new/storage/emulated/0/Android/data/\${pair%%:*}\"")
                appendLine("done")
            } else for (face in storageFaces) {
                for (target in plan.policy.targets) {
                    val pkg = target.packageName
                    val realSrc = "/data/media/0/Android/$face/$pkg"
                    val viewDst = "/mnt/.new/storage/emulated/0/Android/$face/$pkg"
                    val tag = "g7_bind_${face}_$pkg"
                    appendLine("if [ -d ${q(realSrc)} ]; then")
                    appendLine("  ck mkdir_storage bb_mkdir -p ${q(viewDst)}")
                    appendLine("  ck ${q(tag)} bb_mount --bind ${q(realSrc)} ${q(viewDst)}")
                    appendLine("fi")
                }
            }

            // The holder retains its old root. Check the assembled tree before moving it.
            for (bind in privateBinds) {
                appendLine("for pair in \$pairs; do")
                appendLine("  src=${privateMirror(bind)}/\${pair%%:*}")
                appendLine("  dst=/mnt/.new${bind.destination}/\${pair%%:*}")
                appendLine("  expected=\$(bb_stat -c %u:%d:%i \"\$src\") || exit 1")
                appendLine("  [ \"\${expected%%:*}\" = \"\${pair##*:}\" ] && [ \"\$(bb_stat -c %u:%d:%i \"\$dst\")\" = \"\$expected\" ] || step_abort 5 \"私有目录 UID 或设备号/inode 不符：\$dst\"")
                appendLine("done")
            }
            appendLine("ck move bb_mount --move /mnt/.new /")
        }
    }

    fun buildUmountScript(plan: AssemblyPlan, clearDelta: Boolean, named: Boolean = false): String {
        val p = plan.normalized()
        val q = RootDeviceSource::shellLiteral
        val allowClearDelta = clearDelta && isSafeDeltaPathToClear(p.delta.directory)

        return buildString {
            appendLine("#!/system/bin/sh")
            appendCommonHelpers(named)

            if (named) {
                with(NamedAssembly) { unmount(p, clearDelta) }
                return@buildString
            }
            appendLine("[ ! -e /proc/isolation/views ] || step_abort 1 '设备支持独立视图，拒绝全局操作'")
            appendLine("CLEAR_REQUESTED=${if (allowClearDelta) 1 else 0}")
            appendLine("wait_for_release() {")
            appendLine("  n=0")
            appendLine("  while :; do")
            appendLine("    counts=\$(awk '")
            appendLine("      \$1==\"views\" { v=\$2; nv++; if (NF!=2) bad=1 }")
            appendLine("      \$1==\"isolview_active\" { a=\$2; na++; if (NF!=2) bad=1 }")
            appendLine("      END {")
            appendLine("        if (bad || nv!=1 || v!~/^[0-9]+\$/ || na>1 || (na && a!~/^[0-9]+\$/)) exit 1")
            appendLine("        print v, (na ? a : \"legacy\")")
            appendLine("      }' /proc/isolation/status) || step_abort \"\$1\" '读取卸载状态失败，未清空写层'")
            appendLine("    case \"\$counts\" in")
            appendLine("      '0 0') return 0 ;;")
            appendLine("      *' legacy')")
            appendLine("        [ \"\$CLEAR_REQUESTED\" = 0 ] || step_abort \"\$1\" '内核缺少 isolview_active，未清空写层'")
            appendLine("        [ \"\$counts\" != '0 legacy' ] || return 0 ;;")
            appendLine("    esac")
            appendLine("    [ \"\$n\" -lt 100 ] || step_abort \"\$1\" '等待内核释放超时，未清空写层'")
            appendLine("    sleep 0.1 || step_abort \"\$1\" '等待卸载中断，未清空写层'")
            appendLine("    n=\$((n+1))")
            appendLine("  done")
            appendLine("}")
            // ===== Step 1: Read current state =====
            appendLine("step_run 1")
            appendLine("[ \"\$(id -u)\" = '0' ] || step_abort 1 '未获得 root 权限'")
            appendLine("[ -r /proc/isolation/status ] || step_abort 1 '/proc/isolation/status 不可读'")
            appendLine("VIEWS_CNT=\$(awk '\$1 == \"views\" { print \$2; exit }' /proc/isolation/status 2>/dev/null)")
            appendLine("CFG_TARGETS=\$(awk '\$1 == \"cfg_targets\" { print \$2; exit }' /proc/isolation/status 2>/dev/null)")
            appendLine("UTS_HAVE=\$(awk '\$1 == \"uts_have\" { print \$2; exit }' /proc/isolation/status 2>/dev/null)")
            appendLine("PROJ_CNT=\$(awk '\$1 == \"proj\" { print \$2; exit }' /proc/isolation/status 2>/dev/null)")
            appendLine("ACTIVE_INUMS=\$(awk '\$1 == \"V\" { print \$2 }' /proc/isolation/status 2>/dev/null | tr '\\n' ' ')")
            appendLine("echo \"current views=\${VIEWS_CNT:-0} cfg_targets=\${CFG_TARGETS:-0} inums=[\$ACTIVE_INUMS]\"")

            if (!allowClearDelta) {
                appendLine("if [ \"\${VIEWS_CNT:-0}\" = '0' ] && [ \"\${CFG_TARGETS:-0}\" = '0' ] && [ \"\${UTS_HAVE:-0}\" = '0' ] && [ \"\${PROJ_CNT:-0}\" = '0' ]; then")
                appendLine("  cleanup_holders ''")
                appendLine("  wait_for_release 1")
                appendLine("  step_ok 1 '当前设备 views=0 且无残留策略'")
                appendLine("  step_skip 2 '无活跃视图，跳过停止应用'")
                appendLine("  step_skip 3 '无活跃视图与策略，无需拆卸'")
                appendLine("  exit 0")
                appendLine("fi")
            }
            appendLine("step_ok 1 \"检测到 \${VIEWS_CNT:-0} 个视图，\${CFG_TARGETS:-0} 条策略目标\"")

            // ===== Step 2: Optional force-stop target apps =====
            if (p.options.stopBeforeUmount && p.policy.targets.isNotEmpty()) {
                appendLine("step_run 2")
                for (target in p.policy.targets) {
                    appendLine("am force-stop ${q(target.packageName)} >/dev/null 2>&1 || true")
                }
                appendLine("step_ok 2 ${q("已停止 ${p.policy.targets.size} 个目标应用")}")
            } else {
                appendLine("step_skip 2 '跳过拆卸前停止目标应用'")
            }

            // ===== Step 3: Force tear down view + clear kernel policy =====
            appendLine("step_run 3")
            appendLine("printf '!0\\n' > /proc/isolation/ns || step_abort 3 '写入 !0 到 /proc/isolation/ns 失败'")
            appendLine("printf '#BASELINE\\n' > /proc/isolation/config || step_abort 3 '清空 /proc/isolation/config 失败'")
            appendLine("[ ! -e /proc/isolation/uts ] || printf '!\\n' > /proc/isolation/uts 2>/dev/null || true")
            appendLine("[ ! -e /proc/isolation/proj ] || printf '!\\n' > /proc/isolation/proj 2>/dev/null || true")
            appendLine("cleanup_holders \"\$ACTIVE_INUMS\"")
            appendLine("wait_for_release 3")
            if (allowClearDelta) {
                appendLine("DELTA=${q(p.delta.directory)}")
                appendLine("[ ! -L \"\$DELTA\" ] || step_abort 3 '写层为符号链接，拒绝清空'")
                appendLine("[ ! -e \"\$DELTA\" ] || [ -d \"\$DELTA\" ] || step_abort 3 '写层路径不是目录'")
                appendLine("if [ -d \"\$DELTA\" ]; then")
                appendLine("  [ \"\$(realpath \"\$DELTA\")\" = \"\$DELTA\" ] || step_abort 3 '写层路径校验失败'")
                appendLine("  echo \"clearing delta directory: \$DELTA\"")
                appendLine("  rm -rf \"\$DELTA\"/* \"\$DELTA\"/.[!.]* \"\$DELTA\"/..?* || step_abort 3 '清空写层失败，可能有残留数据'")
                appendLine("fi")
                appendLine("step_ok 3 '已强拆视图、清空内核策略并清空写层数据'")
            } else {
                appendLine("step_ok 3 '已强拆视图并清空内核策略（已保留本地视图与写层数据）'")
            }
            appendLine("exit 0")
        }
    }

    private fun StringBuilder.appendCommonHelpers(named: Boolean) {
        appendLine("find_bb() {")
        appendLine("  for p in /data/adb/ksu/bin/busybox /data/adb/ap/bin/busybox /data/adb/magisk/busybox; do")
        appendLine("    [ -x \"\$p\" ] && { echo \"\$p\"; return 0; }")
        appendLine("  done")
        appendLine("  command -v busybox 2>/dev/null || true")
        appendLine("}")
        appendLine("BB=\$(find_bb)")
        appendLine("bb_mount() { if [ -n \"\$BB\" ]; then \"\$BB\" mount \"\$@\"; else mount \"\$@\"; fi; }")
        appendLine("bb_stat()  { if [ -n \"\$BB\" ]; then \"\$BB\" stat \"\$@\";  else stat \"\$@\";  fi; }")
        appendLine("bb_mkdir() { if [ -n \"\$BB\" ]; then \"\$BB\" mkdir \"\$@\"; else mkdir \"\$@\"; fi; }")
        appendLine("step_run()   { printf '@@STEP:%s:RUN@@\\n' \"\$1\"; }")
        appendLine("step_ok()    { printf '@@STEP:%s:OK:%s@@\\n' \"\$1\" \"\$2\"; }")
        appendLine("step_skip()  { printf '@@STEP:%s:SKIP:%s@@\\n' \"\$1\" \"\$2\"; }")
        appendLine("step_abort() { printf '@@STEP:%s:FAIL:%s@@\\n' \"\$1\" \"\$2\"; exit 1; }")
        if (named) return
        appendLine("cleanup_holders() {")
        appendLine("  _inums=\"\$1\"")
        appendLine("  if [ -f /data/local/tmp/.isolview_holder.pid ]; then")
        appendLine("    _hpid=\$(awk '{print \$1; exit}' /data/local/tmp/.isolview_holder.pid 2>/dev/null)")
        appendLine("    if [ -n \"\$_hpid\" ] && [ -r \"/proc/\$_hpid/cmdline\" ]; then")
        appendLine("      if tr '\\0' ' ' < \"/proc/\$_hpid/cmdline\" 2>/dev/null | grep -q 'sleep'; then")
        appendLine("        kill -9 \"\$_hpid\" 2>/dev/null || true")
        appendLine("      fi")
        appendLine("    fi")
        appendLine("    rm -f /data/local/tmp/.isolview_holder.pid 2>/dev/null || true")
        appendLine("  fi")
        appendLine("  if [ -n \"\$_inums\" ]; then")
        appendLine("    for _p in /proc/[0-9]*; do")
        appendLine("      _pid=\${_p#/proc/}")
        appendLine("      [ -r \"\$_p/cmdline\" ] || continue")
        appendLine("      case \"\$(tr '\\0' ' ' < \"\$_p/cmdline\" 2>/dev/null)\" in")
        appendLine("        *'sleep 86400'*)")
        appendLine("          _pinum=\$(bb_stat -Lc %i \"\$_p/ns/mnt\" 2>/dev/null || true)")
        appendLine("          case \" \$_inums \" in *\" \$_pinum \"*) kill -9 \"\$_pid\" 2>/dev/null || true ;; esac")
        appendLine("          ;;")
        appendLine("      esac")
        appendLine("    done")
        appendLine("  fi")
        appendLine("}")
    }
}

internal object PlanExecutor {
    sealed interface SourceCheck {
        data object Ready : SourceCheck
        data object Missing : SourceCheck
        data class Failed(val reason: String) : SourceCheck
    }

    suspend fun checkBindSource(bind: LiveBind, deltaDir: String, create: Boolean): SourceCheck =
        withContext(Dispatchers.IO) {
            val error = AssemblyPlanValidator.validateBind(bind, deltaDir).firstOrNull()
            if (error != null) return@withContext SourceCheck.Failed(error)
            val output = mutableListOf<String>()
            try {
                val result = RootDeviceSource.streamCommand(
                    PlanScriptBuilder.bindSourceScript(bind.source, create), timeoutSeconds = 10,
                ) { output += it }
                when {
                    result.timedOut -> SourceCheck.Failed(appText(R.string.exec_timeout))
                    result.exitCode == 0 -> SourceCheck.Ready
                    !create && result.exitCode == 44 -> SourceCheck.Missing
                    else -> SourceCheck.Failed(output.joinToString("\n").ifBlank { appText(R.string.exec_exit_code, result.exitCode) })
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                SourceCheck.Failed(e.message ?: appText(R.string.exec_root_command))
            }
        }

    private val stepMarker = Regex("^@@STEP:([^:]+):(RUN|OK|SKIP|FAIL)(?::(.*))?@@$")

    // Localize known status markers after parsing. Keep diagnostics and unknown payloads verbatim.
    private val stepSummaries = listOf(
        Regex("通过（([0-9]+) 个目标包，([0-9]+) 张节点表齐全）") to R.string.exec_preflight_ok,
        Regex("写层就绪（(.+)）") to R.string.exec_delta_ready,
        Regex("已校准 ([0-9]+) 个目标包外置目录") to R.string.exec_external_ready,
        Regex("已注册视图 ([0-9]+)（写入 ([0-9]+) 个 UID 策略）") to R.string.exec_registered,
        Regex("视图即根装配完成（([0-9]+) 个实例已就位）") to R.string.exec_root_ready,
        Regex("已重启/停止 ([0-9]+) 个目标应用，下次启动自动切入视图") to R.string.exec_restarted,
        Regex("检测到 ([0-9]+) 个视图，([0-9]+) 条策略目标") to R.string.exec_counts,
        Regex("已停止 ([0-9]+) 个目标应用") to R.string.exec_stopped,
        Regex("已记录独立命名空间 ([0-9]+)") to R.string.exec_namespace,
        Regex("已确认目标 (.+)") to R.string.exec_target,
    )

    private fun stepSummary(detail: String): String {
        val id = when (detail) {
            "已强拆半成品视图并清理 holder 进程（保留本地配置与写层数据）" -> R.string.exec_rollback_partial
            "已拆除旧视图 (!0)" -> R.string.exec_old_removed
            "独立存储将在视图内装配" -> R.string.exec_storage_inside
            "装配成功，无需回滚" -> R.string.exec_rollback_skipped
            "视图未勾选装配后停止目标应用" -> R.string.exec_stop_disabled
            "当前设备 views=0 且无残留策略" -> R.string.exec_empty
            "无活跃视图，跳过停止应用" -> R.string.exec_skip_stop
            "无活跃视图与策略，无需拆卸" -> R.string.exec_skip_unmount
            "跳过拆卸前停止目标应用" -> R.string.exec_keep_apps
            "已强拆视图、清空内核策略并清空写层数据" -> R.string.exec_forced_clear
            "已强拆视图并清空内核策略（已保留本地视图与写层数据）" -> R.string.exec_forced_keep
            "已回滚本次装配，其他视图未修改" -> R.string.exec_rollback_named
            "已定义命名视图，不修改全局策略" -> R.string.exec_defined
            "已停止本视图绑定的目标应用" -> R.string.exec_stopped_named
            "跳过停止应用" -> R.string.exec_stop_skipped
            "已解除当前视图" -> R.string.exec_released
            else -> null
        }
        if (id != null) return appText(id).ifEmpty { detail }
        for ((pattern, resource) in stepSummaries) {
            val match = pattern.matchEntire(detail) ?: continue
            return appText(resource, *match.groupValues.drop(1).toTypedArray()).ifEmpty { detail }
        }
        return detail
    }

    internal fun applyOutputLine(
        steps: List<ExecutionStepRecord>,
        logs: MutableList<String>,
        line: String,
    ): List<ExecutionStepRecord> {
        val trimmed = line.trimEnd('\r')
        val match = stepMarker.matchEntire(trimmed)
        if (match == null) {
            if (trimmed.isNotBlank() && logs.size < 400) {
                logs += trimmed
            }
            return steps
        }
        val stepId = match.groupValues[1]
        val verb = match.groupValues[2]
        val detail = match.groupValues[3]
        val nextStatus = when (verb) {
            "RUN" -> ExecutionStepStatus.Running
            "OK" -> ExecutionStepStatus.Succeeded
            "SKIP" -> ExecutionStepStatus.Skipped
            "FAIL" -> ExecutionStepStatus.Failed
            else -> ExecutionStepStatus.Pending
        }
        if (verb == "FAIL" && detail.isNotBlank() && logs.size < 400) {
            logs += "[步骤 $stepId 失败] $detail"
        }
        return steps.map { rec ->
            // Keep the inner mount error when the outer nsenter reports its generic failure.
            if (rec.id == stepId && rec.status == ExecutionStepStatus.Failed && verb == "FAIL") {
                rec
            } else if (rec.id == stepId) {
                rec.copy(
                    status = nextStatus,
                    summary = when {
                        detail.isBlank() -> rec.summary
                        verb == "OK" || verb == "SKIP" -> stepSummary(detail)
                        else -> detail
                    },
                )
            } else {
                rec
            }
        }
    }

    suspend fun executeMount(
        plan: AssemblyPlan,
        persistPrepared: suspend (AssemblyPlan) -> Unit,
        onProgress: (PlanExecutionReport) -> Unit,
    ): Pair<PlanExecutionReport, DeviceSnapshot> {
        var cleanPlan = plan.normalized()
        val before = RootDeviceSource.read()
        val named = before.namedViews != null
        var steps = PlanScriptBuilder.initialMountSteps().map {
            when {
                named && it.id == "1" -> it.copy(title = appText(R.string.exec_mount_named_check))
                named && it.id == "4" -> it.copy(title = appText(R.string.exec_mount_named_holder))
                else -> it
            }
        }
        val logs = mutableListOf<String>()

        fun emit(running: Boolean, succeeded: Boolean?, headline: String): PlanExecutionReport {
            val report = PlanExecutionReport(
                operation = PlanOperationKind.Mount,
                planId = cleanPlan.id,
                planName = cleanPlan.name,
                running = running,
                succeeded = succeeded,
                headline = headline,
                steps = steps,
                logs = logs.toList(),
            )
            onProgress(report)
            return report
        }

        val errors = mutableListOf<String>().apply {
            addAll(AssemblyPlanValidator.validateForMount(cleanPlan))
            if (before.status is DeviceRead.Unavailable) add(before.status.reason)
            if (named) addAll(NamedAssembly.validate(cleanPlan))
        }
        val checkNodes = cleanPlan.mounts.overrides.any {
            it.targetPath.startsWith("/proc/") || it.targetPath.startsWith("/sys/")
        } ||
            cleanPlan.mounts.instances.any {
                it.nodeRecipe != null || it.nodeEdits.isNotEmpty() || it.addedNodes.isNotEmpty()
            }
        if (errors.isEmpty() && checkNodes) {
            emit(true, null, appText(R.string.exec_checking_nodes))
            try {
                val prepared = NodeTables.prepareMount(cleanPlan)
                if (prepared != cleanPlan) {
                    persistPrepared(prepared)
                    cleanPlan = prepared
                    logs += "节点副本已重建并校验"
                } else logs += "节点副本校验完成"
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                errors += e.message ?: appText(R.string.exec_invalid_copy)
            }
        }
        val replacing = named && cleanPlan.id in before.holders && cleanPlan.id in before.namedViews
        if (replacing && errors.isEmpty()) {
            val oldNs = before.holders.getValue(cleanPlan.id)
            val status = (before.status as? DeviceRead.Available)?.data
            val uids = (before.packageUids as? DeviceRead.Available)?.data.orEmpty()
            val wanted = cleanPlan.policy.targets.mapNotNull { uids[it.packageName] }.toSet()
            if (status?.bindings.orEmpty().any { it.uid in wanted && it.view.namespaceInode != oldNs }) {
                errors += appText(R.string.exec_uid_busy)
            }
            if (before.namedViews.orEmpty().any { (name, def) ->
                    name != cleanPlan.id && AssemblyPlanValidator.pathsOverlap(def.delta, cleanPlan.delta.directory)
                }) errors += appText(R.string.exec_delta_busy)
            if (errors.isEmpty()) {
                emit(true, null, appText(R.string.exec_checking_new))
                try {
                    val checkScript = PlanScriptBuilder.buildMountScript(cleanPlan, named = true, preflightOnly = true)
                    val check = RootDeviceSource.streamCommand(checkScript) { logs += it }
                    if (check.exitCode != 0 || check.timedOut) errors += appText(R.string.exec_rejected)
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    errors += e.message ?: appText(R.string.exec_cannot_check)
                }
            }
        }
        if (errors.isNotEmpty()) {
            val msg = errors.first()
            logs += errors.map { "[校验拒] $it" }
            steps = steps.map {
                if (it.id == "0") it.copy(status = ExecutionStepStatus.Failed, summary = msg) else it
            }
            val snapshot = RootDeviceSource.read()
            val finalReport = emit(running = false, succeeded = false, headline = appText(R.string.exec_failed_validation, msg))
            return finalReport to snapshot
        }

        if (replacing) {
            // Reassemble only a verified local runtime. Never clear the writable layer.
            val (release, after) = executeUmount(plan, clearDelta = false, onProgress = onProgress)
            if (release.succeeded != true) return release to after
        }

        emit(running = true, succeeded = null, headline = appText(R.string.exec_mounting, cleanPlan.name))
        val script = PlanScriptBuilder.buildMountScript(cleanPlan, named)
        var cmdError: String? = null
        val cmdResult = try {
            RootDeviceSource.streamCommand(script, timeoutSeconds = 120L) { line ->
                steps = applyOutputLine(steps, logs, line)
                val active = steps.lastOrNull { it.status == ExecutionStepStatus.Running }
                emit(
                    running = true,
                    succeeded = null,
                    headline = active?.title ?: appText(R.string.exec_mount_running),
                )
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            cmdError = e.message ?: appText(R.string.exec_command_failed)
            StreamingCommandResult(exitCode = -1, timedOut = false)
        }

        if (cmdResult.timedOut) {
            cmdError = appText(R.string.exec_mount_timeout)
            logs += "[超时] $cmdError"
        } else if (cmdError != null) {
            logs += "[错误] $cmdError"
        }

        val scriptOk = cmdError == null && !cmdResult.timedOut && cmdResult.exitCode == 0
        if (!scriptOk) {
            val hasExplicitFail = steps.any { it.status == ExecutionStepStatus.Failed }
            steps = steps.map { rec ->
                when {
                    rec.status == ExecutionStepStatus.Running ->
                        rec.copy(status = ExecutionStepStatus.Failed, summary = cmdError ?: appText(R.string.exec_nonzero_exit, cmdResult.exitCode))
                    !hasExplicitFail && rec.id == "0" && rec.status == ExecutionStepStatus.Pending ->
                        rec.copy(status = ExecutionStepStatus.Failed, summary = cmdError ?: appText(R.string.exec_mount_start_failed))
                    else -> rec
                }
            }
        }

        steps = steps.map { if (it.id == "8") it.copy(status = ExecutionStepStatus.Running) else it }
        emit(running = true, succeeded = null, headline = appText(R.string.exec_mount_reading))
        val snapshot = RootDeviceSource.read()
        val evaluation = PlanStateMachine.evaluate(cleanPlan, snapshot)
        steps = steps.map { rec ->
            if (rec.id == "8") {
                when (evaluation) {
                    is PlanRuntimeEvaluation.MountedMatched -> rec.copy(
                        status = ExecutionStepStatus.Succeeded,
                        summary = appText(
                            R.string.exec_mount_verified,
                            evaluation.viewInode,
                            evaluation.instanceCount,
                            evaluation.totalPlannedInstances,
                            evaluation.activeTargetCount,
                            evaluation.totalPlannedTargets,
                        ),
                    )
                    is PlanRuntimeEvaluation.Unmounted -> rec.copy(
                        status = ExecutionStepStatus.Succeeded,
                        summary = appText(R.string.exec_not_mounted),
                    )
                    is PlanRuntimeEvaluation.MountedDrift -> rec.copy(
                        status = if (scriptOk) ExecutionStepStatus.Failed else ExecutionStepStatus.Succeeded,
                        summary = appText(R.string.exec_drift, evaluation.drifts.firstOrNull()?.detail.orEmpty()),
                    )
                    is PlanRuntimeEvaluation.Unavailable -> rec.copy(
                        status = ExecutionStepStatus.Failed,
                        summary = evaluation.reason,
                    )
                    is PlanRuntimeEvaluation.Loading -> rec
                }
            } else {
                rec
            }
        }

        val overallOk = scriptOk && evaluation is PlanRuntimeEvaluation.MountedMatched
        val failedStep = steps.firstOrNull { it.status == ExecutionStepStatus.Failed }
        val finalHeadline = when {
            overallOk -> appText(R.string.exec_mount_done)
            failedStep != null -> appText(R.string.exec_mount_failed, failedStep.title, failedStep.summary.ifBlank { appText(R.string.exec_see_log) })
            else -> appText(R.string.exec_mount_mismatch)
        }
        val finalReport = emit(running = false, succeeded = overallOk, headline = finalHeadline)
        return finalReport to snapshot
    }

    suspend fun executeUmount(
        plan: AssemblyPlan,
        clearDelta: Boolean = false,
        onProgress: (PlanExecutionReport) -> Unit,
    ): Pair<PlanExecutionReport, DeviceSnapshot> {
        val cleanPlan = plan.normalized()
        val before = RootDeviceSource.read()
        val named = before.namedViews != null
        var steps = PlanScriptBuilder.initialUmountSteps().map {
            if (named && it.id == "3") it.copy(title = appText(R.string.exec_unmount_named)) else it
        }
        val logs = mutableListOf<String>()

        fun emit(running: Boolean, succeeded: Boolean?, headline: String): PlanExecutionReport {
            val report = PlanExecutionReport(
                operation = PlanOperationKind.Umount,
                planId = cleanPlan.id,
                planName = cleanPlan.name,
                running = running,
                succeeded = succeeded,
                headline = headline,
                steps = steps,
                logs = logs.toList(),
            )
            onProgress(report)
            return report
        }

        emit(running = true, succeeded = null, headline = appText(R.string.exec_unmounting))
        val refusal = when {
            before.status is DeviceRead.Unavailable -> before.status.reason
            named && (!AssemblyPlanIds.isValid(cleanPlan.id) || !NamedAssembly.validDelta(cleanPlan.delta.directory)) ->
                appText(R.string.exec_invalid_path)
            else -> null
        }
        if (refusal != null) {
            steps = steps.map { if (it.id == "1") it.copy(status = ExecutionStepStatus.Failed, summary = refusal) else it }
            return emit(false, false, refusal) to before
        }
        val script = PlanScriptBuilder.buildUmountScript(cleanPlan, clearDelta, named)
        var cmdError: String? = null
        val cmdResult = try {
            RootDeviceSource.streamCommand(script, timeoutSeconds = 60L) { line ->
                steps = applyOutputLine(steps, logs, line)
                val active = steps.lastOrNull { it.status == ExecutionStepStatus.Running }
                emit(running = true, succeeded = null, headline = active?.title ?: appText(R.string.exec_unmount_running))
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            cmdError = e.message ?: appText(R.string.exec_command_failed)
            StreamingCommandResult(exitCode = -1, timedOut = false)
        }

        if (cmdResult.timedOut) {
            cmdError = appText(R.string.exec_unmount_timeout)
            logs += "[超时] $cmdError"
        } else if (cmdError != null) {
            logs += "[错误] $cmdError"
        }

        val scriptOk = cmdError == null && !cmdResult.timedOut && cmdResult.exitCode == 0
        if (!scriptOk) {
            steps = steps.map { rec ->
                if (rec.status == ExecutionStepStatus.Running) {
                    rec.copy(status = ExecutionStepStatus.Failed, summary = cmdError ?: appText(R.string.exec_nonzero_exit, cmdResult.exitCode))
                } else {
                    rec
                }
            }
        }

        steps = steps.map { if (it.id == "4") it.copy(status = ExecutionStepStatus.Running) else it }
        emit(running = true, succeeded = null, headline = appText(R.string.exec_unmount_reading))
        val snapshot = RootDeviceSource.read()
        val statusData = (snapshot.status as? DeviceRead.Available)?.data
        val cleanlyUnmounted = statusData != null && if (named) {
            val ns = before.holders[cleanPlan.id]
            snapshot.namedViews?.containsKey(cleanPlan.id) == false &&
                statusData.views.none { it.namespaceInode == ns } &&
                statusData.bindings.none { it.view.namespaceInode == ns }
        } else statusData.views.isEmpty() && statusData.bindings.isEmpty()
        steps = steps.map { rec ->
            if (rec.id == "4") {
                when {
                    cleanlyUnmounted -> rec.copy(
                        status = ExecutionStepStatus.Succeeded,
                        summary = if (named) appText(R.string.exec_unbound) else appText(R.string.exec_zero),
                    )
                    snapshot.status is DeviceRead.Unavailable -> rec.copy(
                        status = ExecutionStepStatus.Failed,
                        summary = snapshot.status.reason,
                    )
                    else -> rec.copy(
                        status = ExecutionStepStatus.Failed,
                        summary = appText(R.string.exec_remaining, statusData?.views?.size ?: "?", statusData?.bindings?.size ?: "?"),
                    )
                }
            } else {
                rec
            }
        }

        val overallOk = scriptOk && cleanlyUnmounted
        val failedStep = steps.firstOrNull { it.status == ExecutionStepStatus.Failed }
        val finalHeadline = when {
            overallOk -> if (clearDelta) appText(R.string.exec_cleared) else appText(R.string.exec_preserved)
            failedStep != null -> appText(R.string.exec_unmount_failed, failedStep.title, failedStep.summary)
            else -> appText(R.string.exec_incomplete)
        }
        val finalReport = emit(running = false, succeeded = overallOk, headline = finalHeadline)
        return finalReport to snapshot
    }
}
