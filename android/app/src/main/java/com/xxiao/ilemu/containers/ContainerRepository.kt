// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.containers

import android.content.Context
import android.util.AtomicFile
import com.xxiao.ilemu.R
import com.xxiao.ilemu.firmware.DownloadState
import com.xxiao.ilemu.firmware.FirmwareMetadata
import com.xxiao.ilemu.replaceCommitted
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import org.json.JSONArray
import java.io.File
import java.util.Collections

internal class ContainerRepository(context: Context) {
    private val context = context.applicationContext
    private val index by lazy { AtomicFile(File(this.context.filesDir, "containers.json")) }
    private val directory by lazy { File(this.context.filesDir, "containers") }

    // The application and its download service share one process and one index.
    // Readers keep the previous immutable snapshot until the atomic write commits.
    fun list(): List<Container> = snapshot.value ?: synchronized(lock) {
        snapshot.value ?: load().also { snapshot.value = it }
    }

    private fun load(): List<Container> {
        if (!index.baseFile.exists() && !File(index.baseFile.path + ".bak").exists()) return emptyList()
        val array = JSONArray(index.openRead().use { it.readBytes().toString(Charsets.UTF_8) })
        return Collections.unmodifiableList(List(array.length()) { Container.fromJson(array.getJSONObject(it)) })
    }

    fun get(id: String): Container = list().firstOrNull { it.id == id } ?: error(context.getString(R.string.error_container_not_found))

    fun save(container: Container) = synchronized(lock) {
        require(container.name.trim().length in 1..80) { context.getString(R.string.container_name_length_error) }
        require(container.cores in Container.AUTO_CORES..Container.MAX_CORES) {
            context.getString(R.string.container_cores_range_error, Container.MAX_CORES)
        }
        val entries = list().toMutableList()
        val position = entries.indexOfFirst { it.id == container.id }
        if (position < 0) entries.add(container) else entries[position] = container
        write(entries)
    }

    fun update(id: String, change: (Container) -> Container) = synchronized(lock) {
        save(change(get(id)))
    }

    fun prepareSession(id: String) = synchronized(lock) {
        val current = get(id)
        val dirty = current.storageTree.isNotEmpty()
        if (current.dirty == dirty && current.error.isEmpty()) current
        else current.copy(dirty = dirty, error = "").also { save(it) }
    }

    fun removeOwned(id: String) {
        val container = get(id)
        // A migrated rootfs remains owned by the user; remove only its list entry.
        if (!container.legacy) PosixFiles.delete(home(container))
        PosixFiles.delete(ownedCache(id))
        synchronized(lock) { write(list().filterNot { it.id == id }) }
        DownloadState.forget(id)
    }

    fun home(container: Container) = File(directory, container.id)
    fun rootfs(container: Container) = if (container.legacy) File(context.filesDir, "rootfs") else File(home(container), "rootfs")
    fun ownedCache(id: String) = File(context.cacheDir, "containers/$id")
    fun cache(container: Container) = if (container.legacy) File(context.cacheDir, "emulator")
        else ownedCache(container.id)

    fun migrateLegacy() = synchronized(lock) {
        val preferences = context.getSharedPreferences("containers", Context.MODE_PRIVATE)
        if (preferences.getBoolean("legacyRegistered", false)) return@synchronized
        val root = File(context.filesDir, "rootfs")
        if (root.isDirectory) {
            val metadata = FirmwareMetadata.inspectRoot(context, root)
            val previous = context.getSharedPreferences("MainActivity", Context.MODE_PRIVATE).getString("device", null)
            val device = previous ?: FirmwareMetadata.models().first().identifier
            if (list().none { it.legacy }) save(Container(name = context.getString(R.string.container_legacy_name), device = device,
                version = metadata.version, build = metadata.build, ready = true, legacy = true))
        }
        preferences.edit().putBoolean("legacyRegistered", true).commit()
    }

    private fun write(entries: List<Container>) {
        val next = Collections.unmodifiableList(entries.toList())
        val json = JSONArray().also { array -> next.forEach { array.put(it.json()) } }
        index.baseFile.replaceCommitted(json.toString().toByteArray())
        snapshot.value = next
    }

    companion object {
        private val lock = Any()
        private val snapshot = MutableStateFlow<List<Container>?>(null)
        val containers = snapshot.asStateFlow()
        fun cached(id: String): Container? = snapshot.value?.firstOrNull { it.id == id }
    }
}
