// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

package com.isolview.manager

import android.app.Application
import androidx.annotation.StringRes

class IsolViewApplication : Application() {
    override fun onCreate() {
        super.onCreate()
        application = this
    }
}

// Only keep the application, never an Activity or a resolved translation.
// Android updates its resources when the system or per-app locale changes.
@Volatile private var application: Application? = null

internal fun appText(@StringRes id: Int, vararg args: Any?): String {
    val app = application ?: return ""
    return if (args.isEmpty()) app.getString(id) else app.getString(id, *args)
}

// Standalone plan tools retain their original diagnostics without an Android context.
internal inline fun modelText(@StringRes id: Int, vararg args: Any?, fallback: () -> String): String =
    appText(id, *args).ifEmpty(fallback)
