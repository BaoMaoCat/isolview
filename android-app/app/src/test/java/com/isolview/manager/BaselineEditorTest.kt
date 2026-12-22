// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlinx.coroutines.runBlocking
import com.isolview.manager.BaselineRepository.NodeCheck

class BaselineEditorTest {
    private val root = "1 0 7:1 / / ro shared:1 - erofs /dev/root ro"
    private val child = "2 1 8:1 / /folder\\040name rw - ext4 /dev/test rw"
    private val original = "$root\n\n$child\n"

    @Test fun structuredEditPreservesOtherRowsAndOptionalFields() {
        val rows = BaselineEditor.parse(original)
        assertEquals("shared:1", rows.first().fields[6])
        assertEquals("", rows.last().fields[6])
        assertEquals(2, rows.last().line)
        val edited = BaselineEditor.update(original, 2, rows.last().fields.toMutableList().also { it[4] = "/new" })
        assertEquals(original.replace("/folder\\040name", "/new"), edited)
        val changes = BaselineEditor.diff(rows, BaselineEditor.parse(edited))
        assertEquals(2, changes.size)
        assertTrue(changes.first().startsWith("− "))
        assertTrue(changes.last().contains("/new"))
    }

    @Test fun addAndDeletePreserveFinalNewline() {
        val fields = BaselineEditor.parse(child).single().fields
        for (end in listOf("", "\n")) {
            val added = BaselineEditor.update(root + end, null, fields)
            assertEquals("$root\n$child$end", added)
            assertEquals(root + end, BaselineEditor.update(added, 1, null))
        }
    }

    @Test fun rejectsInvalidTables() {
        for (invalid in listOf("", "$root\n$root", "$root\u0000", root.replace("7:1", "7:x"),
            root.replace(" - ", " "), root.replace("/ /", "/ relative"), "$root\nbad")) {
            assertThrows(IllegalArgumentException::class.java) { BaselineEditor.validateMountInfo(invalid) }
        }
    }

    @Test fun importNormalizesBomAndWindowsNewlines() {
        val bytes = ("\uFEFF" + original.replace("\n", "\r\n")).byteInputStream()
        assertEquals(original, BaselineEditor.importText(bytes))
    }

    @Test fun reorderedRowsAreVisibleInPreview() {
        val before = BaselineEditor.parse(original)
        assertTrue(BaselineEditor.diff(before, before.reversed()).isNotEmpty())
    }

    private fun resolve(target: String, source: String = "/storage/emulated/0/测试文件", bound: Boolean = false) =
        runBlocking {
            val binds = if (bound) listOf(LiveBind("bind", "/system", "/system")) else emptyList()
            BaselineRepository.resolveDestination(target, source, binds, { it == "/system/etc" }) { path ->
                when {
                    path == "/etc" || path.startsWith("/etc/") -> NodeCheck.Link("/etc", "/system/etc")
                    path == "/system/etc" || path == "/data" || path == "/data/dir" -> NodeCheck.Directory
                    path == "/data/old" -> NodeCheck.Found("/", "/nodes", true)
                    else -> NodeCheck.Missing("/", "/nodes")
                }
            }
        }

    @Test fun directoryUsesSourceNameAndExplicitFilenameWins() {
        for (dir in listOf("/etc", "/etc/")) {
            val result = resolve(dir)
            assertEquals("/etc/测试文件", result.display)
            assertEquals("/system/etc/测试文件", result.path)
            assertTrue(result.missing)
        }
        assertEquals("/etc/测试重命名", resolve("/etc/测试重命名").display)
        assertEquals("/测试文件", resolve("/").path)
        assertEquals("/data/a b.txt", resolve("/data", "/host/a b.txt").path)
        assertEquals(false, resolve("/data", "/host/old").missing)
        assertEquals("/data/old", resolve("/data/old").path)
    }

    @Test fun boundDirectoryStillShowsResolvedName() {
        val result = resolve("/etc", bound = true)
        assertEquals("/etc/测试文件", result.display)
        assertEquals("/system", result.blockedBy)
        assertEquals("/etc/测试重命名", resolve("/etc/测试重命名", bound = true).display)
    }

    @Test fun refusesAmbiguousDirectoryAndMissingFilename() {
        assertThrows(IllegalArgumentException::class.java) { resolve("/data", "") }
        assertThrows(IllegalArgumentException::class.java) { resolve("/data", "/host/dir") }
        assertThrows(IllegalArgumentException::class.java) { resolve("/unknown/") }
        assertEquals("/data/new", resolve("/data/new", "").path)
    }
}
