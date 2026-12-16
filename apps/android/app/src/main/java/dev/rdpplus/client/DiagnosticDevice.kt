package dev.rdpplus.client

import android.content.Context
import java.util.UUID

/** Random installation identity, unrelated to account, advertising or hardware identifiers. */
internal object DiagnosticDevice {
    @Synchronized fun id(context: Context): String {
        val preferences = context.getSharedPreferences("diagnostics", Context.MODE_PRIVATE)
        val current = preferences.getString("device_uuid", null)
        if (current != null && runCatching { UUID.fromString(current).toString() == current }.getOrDefault(false)) return current
        return UUID.randomUUID().toString().also { preferences.edit().putString("device_uuid", it).apply() }
    }
}
