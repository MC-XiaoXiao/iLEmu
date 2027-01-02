// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.containers

import androidx.compose.runtime.Immutable
import org.json.JSONArray
import org.json.JSONObject
import java.util.UUID

// Preserve unknown fields, nested objects and array order without exposing mutable JSON.
// Sorting object keys also makes differently ordered serializations compare equal.
@Immutable
internal class JsonObjectValue private constructor(private val encoded: String) {
    fun json(): JSONObject = JSONObject(encoded)
    override fun equals(other: Any?) = other is JsonObjectValue && encoded == other.encoded
    override fun hashCode() = encoded.hashCode()

    companion object {
        fun of(value: JSONObject) = JsonObjectValue(canonical(value).toString())

        private fun canonical(value: Any): Any = when (value) {
            is JSONObject -> JSONObject().apply {
                for (key in value.keys().asSequence().sorted()) put(key, canonical(value.get(key)))
            }
            is JSONArray -> JSONArray().apply {
                for (index in 0 until value.length()) put(canonical(value.get(index)))
            }
            else -> value
        }
    }
}

@Immutable
internal data class Container(
    val id: String = UUID.randomUUID().toString(),
    val name: String,
    val device: String,
    val version: String = "",
    val build: String = "",
    val ready: Boolean = false,
    val legacy: Boolean = false,
    val storageTree: String = "",
    val headless: Boolean = false,
    val cores: Int = AUTO_CORES,
    val dirty: Boolean = false,
    val error: String = "",
    val decryptionKey: String = "",
    val firmware: JsonObjectValue? = null,
    private val extras: JsonObjectValue? = null,
) {
    fun json(): JSONObject {
        val result = extras?.json() ?: JSONObject()
        // Keep a legacy explicit null until a real edit replaces its safe default.
        fun field(key: String, value: Any, default: Any = "") {
            if (value != default || !result.has(key) || !result.isNull(key)) result.put(key, value)
        }
        result.put("id", id)
        field("name", name)
        field("device", device)
        field("version", version)
        field("build", build)
        field("ready", ready, false)
        field("legacy", legacy, false)
        field("storageTree", storageTree)
        field("headless", headless, false)
        field("cores", cores, AUTO_CORES)
        field("decryptionKey", decryptionKey)
        field("dirty", dirty, false)
        field("error", error)
        firmware?.let { result.put("firmware", it.json()) }
        return result
    }

    companion object {
        const val AUTO_CORES = 0
        const val MAX_CORES = 8

        private val fields = setOf("id", "name", "device", "version", "build", "ready", "legacy",
            "storageTree", "headless", "cores", "dirty", "error", "decryptionKey", "firmware")

        private fun JSONObject.text(key: String): String = if (!isNull(key)) getString(key) else ""

        fun fromJson(j: JSONObject) = Container(
            id = j.getString("id").also { UUID.fromString(it) }, name = j.text("name"),
            device = j.text("device"), version = j.text("version"), build = j.text("build"),
            ready = j.optBoolean("ready"), legacy = j.optBoolean("legacy"),
            storageTree = j.text("storageTree"), headless = j.optBoolean("headless"),
            cores = j.optInt("cores", AUTO_CORES).takeIf { it in AUTO_CORES..MAX_CORES } ?: AUTO_CORES,
            dirty = j.optBoolean("dirty"), error = j.text("error"), decryptionKey = j.text("decryptionKey"),
            firmware = j.optJSONObject("firmware")?.let(JsonObjectValue::of),
            extras = JSONObject().apply {
                for (key in j.keys()) {
                    if (key !in fields || j.isNull(key) || (key == "firmware" && j.optJSONObject(key) == null)) {
                        put(key, j.get(key))
                    }
                }
            }.takeIf { it.length() > 0 }?.let(JsonObjectValue::of),
        )
    }
}
