// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import java.nio.file.Files
import org.junit.Assert.*
import org.junit.Test

class AssemblyPlanTest {
    private val specSampleJson = """
        {
          "schema_version": 1,
          "id": "mt_default",
          "name": "MT + Termux 标准隔离",
          "updated_at": "2026-12-12T10:30:00+08:00",
          "policy": {
            "target_packages": [
              "bin.mt.plus.canary",
              "com.example.test.app.syscalldemo",
              "com.termux"
            ],
            "baseline_path": "/data/isolation/mount_baseline.txt",
            "uts": {
              "enabled": false,
              "release": "",
              "version": ""
            },
            "proj_hide_ids": []
          },
          "base": {
            "image_path": "/data/local/tmp/base.erofs",
            "mount_point": "/mnt/base",
            "expected_md5": ""
          },
          "mounts": {
            "mntinfo": "/data/local/tmp/cap/mountinfo",
            "servelist": "/data/local/tmp/cap/serve_list.txt",
            "instances": [
              {
                "scope": "/",
                "target_subpath": "",
                "nodes": "/data/local/tmp/cap/root.mnt.fixed",
                "live": "/mnt/.live",
                "use_servelist": true
              },
              {
                "scope": "/data",
                "target_subpath": "/data",
                "nodes": "/data/local/tmp/cap/data.mnt.fixed",
                "live": "/data",
                "use_servelist": false
              },
              {
                "scope": "/proc",
                "target_subpath": "/proc",
                "nodes": "/data/local/tmp/cap/proc.mnt.slim.fixed",
                "live": "/mnt/.rp",
                "use_servelist": true
              },
              {
                "scope": "/storage",
                "target_subpath": "/storage",
                "nodes": "/data/local/tmp/cap/storage.mnt.fixed",
                "live": "/storage",
                "use_servelist": false
              }
            ],
            "live_binds": [
              { "mode": "rbind", "src": "/data/app",          "dst": "/data/app" },
              { "mode": "rbind", "src": "/sys",               "dst": "/sys" },
              { "mode": "rbind", "src": "/dev",               "dst": "/dev" },
              { "mode": "rbind", "src": "/apex",              "dst": "/apex" },
              { "mode": "rbind", "src": "/vendor",            "dst": "/vendor" },
              { "mode": "bind",  "src": "/system",            "dst": "/system" },
              { "mode": "bind",  "src": "/linkerconfig",      "dst": "/linkerconfig" },
              { "mode": "bind",  "src": "/data/fonts",        "dst": "/data/fonts" },
              { "mode": "bind",  "src": "/mnt/.rp/sys/kernel/random/boot_id", "dst": "/proc/sys/kernel/random/boot_id" },
              { "mode": "rbind", "src": "/data/user/0",       "dst": "/data/data" },
              { "mode": "rbind", "src": "/data/user/0",       "dst": "/data/user/0" },
              { "mode": "rbind", "src": "/data/user_de/0",    "dst": "/data/user_de/0" }
            ],
            "target_storage_faces": ["data", "obb", "media"]
          },
          "delta": {
            "dir": "/data/isolation/delta/mt_default",
            "selinux_context": "u:object_r:mt_delta_file:s0"
          },
          "options": {
            "force_stop_targets_after_mount": true,
            "force_stop_targets_before_umount": true
          }
        }
    """.trimIndent()

    @Test
    fun decodesSpecSchemaAndRoundTripsWithoutForbiddenFieldsOrHideInView() {
        val decoded = AssemblyPlanCodec.decode(specSampleJson)
        assertEquals(AssemblyPlanDefaults.createMtDefault("2026-12-12T10:30:00+08:00"), decoded)
        assertEquals(12, decoded.mounts.liveBinds.size)

        val encoded = AssemblyPlanCodec.encode(decoded, pretty = true)
        for (forbidden in AssemblyPlanCodec.ForbiddenKeys + "hide_in_view") {
            assertFalse("Encoded JSON must never contain $forbidden", encoded.contains("\"$forbidden\""))
        }
        assertEquals(decoded, AssemblyPlanCodec.decode(encoded))
    }

    @Test
    fun rejectsForbiddenRuntimeFieldsInImportedJson() {
        for (forbidden in listOf("ns_inum", "holder_pid", "is_mounted", "last_result")) {
            val polluted = specSampleJson.replaceFirst(
                "\"schema_version\": 1,",
                "\"schema_version\": 1,\n  \"$forbidden\": 12345,",
            )
            val err = assertThrows(IllegalArgumentException::class.java) {
                AssemblyPlanCodec.decode(polluted, rejectForbiddenFields = true)
            }
            assertTrue(err.message.orEmpty().contains(forbidden))
        }
    }

    @Test
    fun enforcesSection7SecurityBoundariesForLiveBindsAndUtsRelease() {
        val base = AssemblyPlanDefaults.createMtDefault("2026-12-12T10:30:00+08:00")

        for (forbiddenPath in listOf("/data/local/tmp", "/data/adb", "/data/isolation", base.delta.directory)) {
            val illegalBindPlan = base.copy(
                mounts = base.mounts.copy(
                    liveBinds = base.mounts.liveBinds + LiveBind("rbind", forbiddenPath, forbiddenPath),
                ),
            )
            val errors = AssemblyPlanValidator.validateForSave(illegalBindPlan)
            assertTrue("Expected §7.1 error for $forbiddenPath, got $errors", errors.any { it.contains("§7.1") })
        }

        val badUtsFormat = base.copy(
            policy = base.policy.copy(
                uts = PlanUts(enabled = true, release = "custom-kernel-no-semver", version = ""),
            ),
        )
        assertTrue(AssemblyPlanValidator.validateForSave(badUtsFormat).any { it.contains("major.minor.patch") })

        val goodUtsFormat = base.copy(
            policy = base.policy.copy(
                uts = PlanUts(enabled = true, release = "6.1.172-android14-11", version = "#1 SMP PREEMPT"),
            ),
        )
        assertTrue(AssemblyPlanValidator.validateForSave(goodUtsFormat).isEmpty())
    }

    @Test
    fun directoryRepositoryStoresProfilesAsIndividualJsonFiles() {
        val dir = Files.createTempDirectory("isolview_profiles_test").toFile()
        try {
            val repo = AssemblyPlanDirectoryRepository(dir)
            val seeded = repo.ensureInitialized()
            assertEquals(1, seeded.size)
            assertEquals("mt_default", seeded.single().id)
            assertTrue(repo.profileFile("mt_default").isFile)
            assertEquals("mt_default", repo.getSelectedId())

            val second = AssemblyPlanDefaults.createBlank("custom_game", "游戏隔离方案", "2026-12-12T11:00:00+08:00")
                .copy(policy = seeded.single().policy.copy(targets = listOf(PlanTarget("com.termux"))))
            assertEquals("/data/isolation/delta/custom_game", second.delta.directory)
            repo.save(second)
            repo.setSelectedId("custom_game")

            assertTrue(repo.profileFile("custom_game").isFile)
            assertEquals("custom_game", repo.getSelectedId())
            assertEquals(listOf("mt_default", "custom_game"), repo.loadAll().map { it.id })

            repo.delete("custom_game")
            assertFalse(repo.profileFile("custom_game").exists())
            assertEquals(listOf("mt_default"), repo.loadAll().map { it.id })
        } finally {
            dir.deleteRecursively()
        }
    }
}
