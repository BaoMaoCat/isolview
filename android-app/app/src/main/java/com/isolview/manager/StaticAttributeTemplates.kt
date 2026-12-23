// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import java.util.UUID

internal data class StaticOverrideTemplate(
    val id: String,
    val label: String,
    val targetPath: String,
    val description: String,
    val contentProvider: () -> String,
)

internal object StaticAttributeTemplates {
    fun generateBootId(): String = "${UUID.randomUUID().toString().lowercase()}\n"

    val templates: List<StaticOverrideTemplate> get() = listOf(
        StaticOverrideTemplate(
            id = "proc_version",
            label = "/proc/version",
            targetPath = "/proc/version",
            description = modelText(R.string.iv_template_version) { "统一内核版本字符串（单行）" },
            contentProvider = {
                "Linux version 6.1.172-android14-11-isolview (build-user@build-host) (Android clang) #1 SMP PREEMPT Thu Jan 1 00:00:00 UTC 1970\n"
            },
        ),
        StaticOverrideTemplate(
            id = "proc_cmdline",
            label = "/proc/cmdline",
            targetPath = "/proc/cmdline",
            description = modelText(R.string.iv_template_cmdline) { "清理调试与解锁参数后的启动命令行模板" },
            contentProvider = {
                "androidboot.verifiedbootstate=green androidboot.hardware=shusky androidboot.bootdevice=13200000.ufs\n"
            },
        ),
        StaticOverrideTemplate(
            id = "proc_cpuinfo",
            label = "/proc/cpuinfo",
            targetPath = "/proc/cpuinfo",
            description = modelText(R.string.iv_template_cpu) { "最小自洽 ARM64 处理器信息模板" },
            contentProvider = {
                buildString {
                    for (idx in 0..8) {
                        appendLine("processor\t: $idx")
                        appendLine("BogoMIPS\t: 49.15")
                        appendLine("Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics")
                        appendLine("CPU implementer\t: 0x41")
                        appendLine("CPU architecture: 8")
                        appendLine("CPU variant\t: 0x0")
                        appendLine("CPU part\t: 0xd05")
                        appendLine("CPU revision\t: 0")
                        appendLine()
                    }
                }
            },
        ),
        StaticOverrideTemplate(
            id = "cpu_possible",
            label = "cpu/possible",
            targetPath = "/sys/devices/system/cpu/possible",
            description = modelText(R.string.iv_template_possible) { "与 online 核数范围对齐的可能 CPU 范围" },
            contentProvider = { "0-8\n" },
        ),
        StaticOverrideTemplate(
            id = "cpu_present",
            label = "cpu/present",
            targetPath = "/sys/devices/system/cpu/present",
            description = modelText(R.string.iv_template_present) { "与 online 核数范围对齐的在位 CPU 范围" },
            contentProvider = { "0-8\n" },
        ),
        StaticOverrideTemplate(
            id = "apex_info_list",
            label = "apex-info-list.xml",
            targetPath = "/apex/apex-info-list.xml",
            description = modelText(R.string.iv_template_apex) { "pt=/apex 子树内局部 APEX 模块清单覆写模板" },
            contentProvider = {
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<apex-info-list>\n</apex-info-list>\n"
            },
        ),
    )

    fun hiddenNetInterfaces(ptHides: List<String>): List<String> = ptHides.mapNotNull { raw ->
        val path = normalizePosixPath(raw)
        val prefix = when {
            path.startsWith("/sys/class/net/") -> "/sys/class/net/"
            path.startsWith("/sys/devices/virtual/net/") -> "/sys/devices/virtual/net/"
            else -> return@mapNotNull null
        }
        val iface = path.removePrefix(prefix)
        if (iface.isEmpty() || '/' in iface) null else iface
    }.distinct()

    fun netHideConsistencyWarnings(ptHides: List<String>, procNetDevText: String? = null): List<String> {
        val hidden = hiddenNetInterfaces(ptHides)
        if (hidden.isEmpty()) return emptyList()
        if (procNetDevText == null) {
            return listOf(
                modelText(R.string.iv_network_warning, hidden.joinToString(", ")) { "已隐藏网卡（${hidden.joinToString(", ")}）：/proc/net/dev 经 /proc/self/net 读取网络命名空间活态表，仍可能列出这些接口，需在网络平面进一步过滤。" },
            )
        }
        val present = procNetDevText.lineSequence()
            .filter { ':' in it }
            .map { it.substringBefore(':').trim() }
            .filter { it.isNotEmpty() }
            .toSet()
        val leaks = hidden.filter { it in present }
        return if (leaks.isEmpty()) {
            emptyList()
        } else {
            listOf(modelText(R.string.iv_network_visible, leaks.joinToString(", ")) { "一致性提醒：${leaks.joinToString(", ")} 已加入 pt_hide，但仍出现在 /proc/net/dev 中。" })
        }
    }
}
