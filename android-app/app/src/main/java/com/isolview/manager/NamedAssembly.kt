// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

/** The v134 command port uses space-delimited tokens. Never quote inside a token. */
internal object NamedAssembly {
    fun runtimeMntinfo(p: AssemblyPlan): String = "/data/isolation/profiles/${p.id}/mountinfo.runtime"

    fun definition(p: AssemblyPlan, mntinfoPath: String = p.mounts.mntinfo): String = buildString {
        append("define name=${p.id} baseline=${p.base.mountPoint}")
        append(" mntmap=${p.mounts.instances.first { it.targetSubpath.isEmpty() }.nodes}")
        append(" delta=${p.delta.directory} mntinfo=$mntinfoPath")
        if (p.mounts.instances.any { it.useServelist } || p.mounts.overrides.isNotEmpty()) append(" servelist=${p.mounts.servelist}")
    }

    fun validate(p: AssemblyPlan): List<String> = buildList {
        val fields = listOf(p.base.mountPoint, p.delta.directory, p.mounts.mntinfo) +
            p.mounts.instances.map { it.nodes } +
            if (p.mounts.instances.any { it.useServelist } || p.mounts.overrides.isNotEmpty()) listOf(p.mounts.servelist) else emptyList()
        if (fields.any { path -> path.any { it.isWhitespace() || it.isISOControl() } }) {
            add(modelText(R.string.iv_named_path) { "命名视图的资源路径不支持空白字符和控制字符" })
        }
        if (p.mounts.instances.none { it.targetSubpath.isEmpty() }) add(modelText(R.string.iv_root_missing) { "缺少根实例" })
        else if (definition(p).toByteArray().size >= 4096) add(modelText(R.string.iv_view_bytes) { "视图定义超过 4095 字节" })
        if (!validDelta(p.delta.directory)) add(modelText(R.string.iv_named_delta) { "命名视图的写层需要使用 /data/isolation/delta 下的独立子目录" })
    }

    fun validDelta(path: String) =
        path.startsWith("/data/isolation/delta/") && path.split('/').drop(1).all { it.isNotEmpty() && it != "." && it != ".." }

    private fun StringBuilder.helpers(p: AssemblyPlan) {
        appendLine("NAME=${RootDeviceSource.shellLiteral(p.id)}")
        appendLine("DELTA=${RootDeviceSource.shellLiteral(p.delta.directory)}")
        appendLine($$"""
            VIEWS=/proc/isolation/views
            STATUS=/proc/isolation/status
            FILE=/data/isolation/holders/$NAME.pid
            holder_matches() {
              [ -n "$BG" ] && [ -n "$START" ] &&
                [ "$(awk '{print $22}' "/proc/$BG/stat" 2>/dev/null)" = "$START" ] &&
                [ "$(bb_stat -Lc %i "/proc/$BG/ns/mnt" 2>/dev/null)" = "$INUM" ]
            }
            view_row() {
              awk -F '\t' -v n="$NAME" '("id:" $1)==("id:" n) {print;exit}' "$VIEWS"
            }
            delta_free() {
              awk -F '\t' -v d="$DELTA/" '$4!="" && (index(d,$4"/")==1 || index($4"/",d)==1) {exit 1}' "$VIEWS" &&
              awk -F '\t' -v d="$DELTA/" '/^I / && $3!="" && (index(d,$3"/")==1 || index($3"/",d)==1) {exit 1}' "$STATUS"
            }
            drop_when_free() {
              retry=0
              while ! printf 'drop name=%s\n' "$NAME" 2>/dev/null > "$VIEWS"; do
                [ "$retry" -lt 100 ] || return 1
                sleep 0.1 || return 1
                retry=$((retry+1))
              done
            }
        """.trimIndent())
    }

    fun StringBuilder.begin(p: AssemblyPlan) {
        helpers(p)
        appendLine($$"""
            RECORDED=0
            BOUND=''
            BG=''
            START=''
            INUM=''
            rollback_on_exit() {
              rc=$?
              trap - EXIT
              step_run 6
              failed=0
              for uid in $BOUND; do
                printf 'unbind name=%s uid=%s\n' "$NAME" "$uid" > "$VIEWS" || failed=1
              done
              if [ "$RECORDED" = 1 ] && holder_matches &&
                 awk -v ns="$INUM" '$1=="V" && $2==ns {ok=1} END {exit !ok}' "$STATUS"; then
                printf '!%s\n' "$INUM" > /proc/isolation/ns || failed=1
              fi
              if holder_matches; then kill "$BG" || failed=1; fi
              if drop_when_free; then
                rm -f "$FILE" "$FILE.tmp"
              else
                failed=1
              fi
              [ "$failed" = 0 ] || step_abort 6 '部分资源仍被占用，保留本视图记录供重试'
              step_ok 6 '已回滚本次装配，其他视图未修改'
              exit "$rc"
            }
        """.trimIndent())
    }

    fun StringBuilder.define(p: AssemblyPlan) {
        appendLine($$"""
            step_run 1
            [ -w "$VIEWS" ] && [ -z "$(view_row)" ] || step_abort 1 '同名定义已存在或 views 不可写，请先解除原装配'
            delta_free || step_abort 1 '写层与其他视图重叠'
            for uid in $UNIQUE_UIDS; do
              awk -v u="$uid" '$1=="C" && $2==u {exit 1}' "$STATUS" || step_abort 1 "UID $uid 已有绑定"
            done
            [ ! -L /data/isolation ] && [ ! -L /data/isolation/holders ] &&
              mkdir -p /data/isolation/holders && chmod 0700 /data/isolation/holders ||
              step_abort 1 '无法准备 holder 目录'
            [ ! -L "$FILE" ] && [ ! -L "$FILE.tmp" ] || step_abort 1 '记录路径异常'
            MNTINFO_RT="/data/isolation/profiles/$NAME/mountinfo.runtime"
            mkdir -p "/data/isolation/profiles/$NAME" && chmod 0700 "/data/isolation/profiles/$NAME" || step_abort 1 '创建运行时 mountinfo 目录失败'
            awk '$5 !~ /^\/apex\//' "$MNTINFO" > "$MNTINFO_RT.tmp" &&
              awk '$5 ~ /^\/apex\//' /proc/1/mountinfo >> "$MNTINFO_RT.tmp" &&
              [ -s "$MNTINFO_RT.tmp" ] && mv -f "$MNTINFO_RT.tmp" "$MNTINFO_RT" &&
              chmod 0600 "$MNTINFO_RT" || step_abort 1 '生成运行时 mountinfo (apex 同步) 失败'
            printf '%s\n' $${RootDeviceSource.shellLiteral(definition(p, runtimeMntinfo(p)))} > "$VIEWS" || step_abort 1 '注册命名视图失败'
            trap 'rollback_on_exit' EXIT
            trap 'exit 130' INT TERM
            step_ok 1 '已定义命名视图，不修改全局策略'
            mkdir -p "$DELTA" && [ "$(realpath "$DELTA")" = "$DELTA" ] || step_abort 2 '写层路径异常'
        """.trimIndent())
    }

    fun StringBuilder.record() {
        appendLine($$"""
            RECORDED=1
            (umask 077; printf '%s %s %s\n%s\n%s\n%s\n%s\n%s\n' "$BG" "$INUM" "$START" "$UNIQUE_UIDS" "$PKG_UID_PAIRS" "$DELTA" "$MNTINFO" "$SERVELIST" > "$FILE.tmp") &&
              mv -f "$FILE.tmp" "$FILE" || step_abort 4 '保存独立 holder 记录失败'
            step_ok 4 "已记录独立命名空间 $INUM"
        """.trimIndent())
    }

    fun StringBuilder.bind() {
        appendLine($$"""
            for uid in $UNIQUE_UIDS; do
              printf 'bind name=%s uid=%s\n' "$NAME" "$uid" > "$VIEWS" || step_abort 5 "UID $uid 已归属其他视图或绑定失败"
              BOUND="$BOUND $uid"
              awk -v u="$uid" -v ns="$INUM" '$1=="C" && $2==u && $3==ns {ok=1} END {exit !ok}' "$STATUS" ||
                step_abort 5 "UID $uid 绑定回读不符"
            done
            trap - EXIT INT TERM
        """.trimIndent())
    }

    fun StringBuilder.unmount(p: AssemblyPlan, clearDelta: Boolean) {
        helpers(p)
        appendLine($$"""
            step_run 1
            [ "$(id -u)" = 0 ] && [ -w "$VIEWS" ] || step_abort 1 '无命名视图管理权限'
            [ -f "$FILE" ] && [ ! -L "$FILE" ] && [ "$(bb_stat -c %u "$FILE")" = 0 ] ||
              step_abort 1 '缺少可信 holder 记录，拒绝拆除未知视图'
            {
              read -r BG INUM START
              read -r UIDS
              read -r PAIRS
              read -r SAVED_DELTA
            } < "$FILE" || step_abort 1 'holder 记录不完整'
            for n in "$BG" "$INUM" "$START" $UIDS; do
              case "$n" in ''|*[!0-9]*) step_abort 1 'holder 记录损坏' ;; esac
            done
            [ "$INUM" != 0 ] && [ "$BG" -gt 1 ] &&
              [ "$(view_row | cut -f4)" = "$SAVED_DELTA" ] || step_abort 1 '视图归属校验失败，拒绝拆除'
            [ "$${if (clearDelta) 1 else 0}" = 0 ] || [ "$SAVED_DELTA" = "$DELTA" ] ||
              step_abort 1 '写层路径已修改，请保留原写层'
            ACTIVE=$(awk -v ns="$INUM" '$1=="V" && $2==ns {print $2}' "$STATUS") || step_abort 1 '读取状态失败'
            if [ -n "$ACTIVE" ]; then
              holder_matches || step_abort 1 'holder 身份变化，拒绝拆除'
            fi
            step_ok 1 "已确认目标 $NAME"
        """.trimIndent())
        if (p.options.stopBeforeUmount) appendLine($$"""
            step_run 2
            for pair in $PAIRS; do
              pkg=${pair%%:*}
              uid=${pair##*:}
              awk -v u="$uid" -v ns="$INUM" '$1=="C" && $2==u && $3==ns {ok=1} END {exit !ok}' "$STATUS" || continue
              awk -v p="$pkg" -v u="$uid" '$1==p && $2==u {ok=1} END {exit !ok}' /data/system/packages.list || continue
              am force-stop "$pkg" || step_abort 2 "停止 $pkg 失败"
            done
            step_ok 2 '已停止本视图绑定的目标应用'
        """.trimIndent()) else appendLine("step_skip 2 '跳过停止应用'")
        appendLine($$"""
            step_run 3
            for uid in $UIDS; do
              printf 'unbind name=%s uid=%s\n' "$NAME" "$uid" 2>/dev/null > "$VIEWS" || true
            done
            [ "$(view_row | cut -f5)" = apps=0 ] || step_abort 3 '仍有未解除的应用绑定'
            if [ -n "$ACTIVE" ]; then
              printf '!%s\n' "$INUM" > /proc/isolation/ns || step_abort 3 '解除目标命名空间失败'
            fi
            if holder_matches; then kill "$BG" || step_abort 3 '停止 holder 失败'; fi
            drop_when_free || step_abort 3 '仍有挂载引用，已保留记录与写层，请在进程退出后重试'
            rm -f "$FILE" || step_abort 3 '删除 holder 记录失败'
        """.trimIndent())
        if (clearDelta) appendLine($$"""
            delta_free && [ -d "$DELTA" ] && [ "$(realpath "$DELTA")" = "$DELTA" ] ||
              step_abort 3 '写层路径异常或仍被其他视图使用，未清空'
            rm -rf "$DELTA"/* "$DELTA"/.[!.]* "$DELTA"/..?* || step_abort 3 '清空写层失败'
        """.trimIndent())
        appendLine("step_ok 3 '已解除当前视图'")
        appendLine("exit 0")
    }
}
