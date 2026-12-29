package com.limelight.preferences

import android.content.Context
import android.content.SharedPreferences
import android.net.Uri
import android.provider.OpenableColumns
import androidx.core.content.edit
import androidx.preference.PreferenceManager
import com.limelight.LimeLog
import com.limelight.R
import com.limelight.framegen.VulkanDriverNative
import org.json.JSONException
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.util.zip.ZipInputStream

data class InstalledVulkanDriver(
    val folderName: String,
    val dir: File,
    val name: String,
    val version: String,
    val author: String,
    val libraryName: String
) {
    val label: String
        get() = if (version.isBlank()) name else "$name ($version)"
}

/**
 * Manages user-installed Vulkan drivers (Mesa Turnip and similar packages) for
 * the framegen/PyroWave Vulkan paths, following the zip layout Eden and
 * peanuts-native use: a flat driver directory with meta.json ("libraryName"
 * naming the .so) plus the driver libraries.
 */
object VulkanDriverStore {
    const val PREF_SELECTED_FOLDER = "pref_vulkan_driver_folder"
    const val PREF_ENTRY = "pref_vulkan_driver"

    private const val INSTALLING = ".installing"
    private const val REPLACED_PREFIX = ".replaced-"
    private const val MAX_FILES = 256
    private const val MAX_META = 64 * 1024
    private const val MAX_BYTES = 512L * 1024 * 1024
    private val lock = Any()

    fun root(context: Context): File = File(context.filesDir, "gpu_drivers")

    fun prefs(context: Context): SharedPreferences =
        PreferenceManager.getDefaultSharedPreferences(context)

    fun selectedFolder(context: Context): String =
        prefs(context).getString(PREF_SELECTED_FOLDER, "").orEmpty()

    fun installed(context: Context): List<InstalledVulkanDriver> {
        val root = root(context)
        val dirs = root.listFiles { file -> file.isDirectory && !file.name.startsWith(".") }
            ?: return emptyList()
        return dirs.mapNotNull { readDriver(it) }.sortedBy { it.name.lowercase() }
    }

    fun selected(context: Context): InstalledVulkanDriver? {
        if (!VulkanDriverNative.isAvailable()) return null
        val folder = selectedFolder(context)
        if (folder.isBlank()) return null
        return installed(context).firstOrNull { it.folderName == folder }
    }

    /** Whether the stored selection differs from the driver already active in this process. */
    fun isRestartRequired(context: Context): Boolean {
        val selectedPath = selected(context)?.dir?.absolutePath.orEmpty()
        return VulkanDriverNative.isRestartRequired(selectedPath)
    }

    /** Persists the selection and forwards it to the native loader. */
    fun select(context: Context, folderName: String?): Boolean {
        if (!VulkanDriverNative.isAvailable()) {
            if (folderName == null) {
                prefs(context).edit { putString(PREF_SELECTED_FOLDER, "") }
            }
            return false
        }
        prefs(context).edit { putString(PREF_SELECTED_FOLDER, folderName.orEmpty()) }
        return applySelection(context)
    }

    /**
     * Applies the stored selection to the native loader. Returns false when the
     * process already opened a Vulkan loader (the change needs an app restart)
     * or when custom Vulkan drivers are unavailable on this device.
     */
    fun applySelection(context: Context): Boolean {
        if (!VulkanDriverNative.isAvailable()) return false
        val driver = selected(context)
        return try {
            VulkanDriverNative.setDriverDir(driver?.dir?.absolutePath)
        } catch (t: Throwable) {
            LimeLog.warning("Failed to apply Vulkan driver: ${t.message}")
            false
        }
    }

    /**
     * Applies the stored selection once at process start, before any Vulkan probe.
     * The system selection is applied too so PyroWave/Granite loader initialization
     * is routed through libvkdriver and tracked for later driver changes.
     */
    fun applyOnAppStart(context: Context) {
        try {
            if (!VulkanDriverNative.isAvailable()) return
            val driver = selected(context)
            if (!VulkanDriverNative.setDriverDir(driver?.dir?.absolutePath)) {
                LimeLog.warning("Vulkan driver not applied at startup: loader already initialized")
            }
        } catch (t: Throwable) {
            LimeLog.warning("Failed to apply Vulkan driver at startup: ${t.message}")
        }
    }

    fun remove(context: Context, driver: InstalledVulkanDriver) {
        synchronized(lock) {
            val wasSelected = selectedFolder(context) == driver.folderName
            deleteTree(driver.dir)
            if (wasSelected) {
                select(context, null)
            }
        }
    }

    @Throws(IOException::class)
    fun installFromZip(context: Context, uri: Uri): InstalledVulkanDriver {
        synchronized(lock) {
            val root = root(context)
            if (!root.exists() && !root.mkdirs()) {
                throw IOException(context.getString(R.string.error_vulkan_driver_dir_create_failed))
            }
            recover(root)
            val temp = File(root, INSTALLING)
            deleteTree(temp)
            if (!temp.mkdirs()) {
                throw IOException(context.getString(R.string.error_vulkan_driver_temp_create_failed))
            }
            try {
                val input = context.contentResolver.openInputStream(uri)
                    ?: throw IOException(context.getString(R.string.error_vulkan_driver_open_failed))
                val meta = input.use { unpack(context, it, temp) }
                val fallback = queryDisplayName(context, uri)
                    ?.replace(Regex("(?i)(\\.adpkg)?\\.zip$"), "")
                    .orEmpty()
                val folderName = sanitize(meta.optString("name").trim()).ifEmpty {
                    sanitize(fallback).ifEmpty { "driver" }
                }
                val library = meta.optString("libraryName").trim()
                if (library.isEmpty() || library.contains('/') || library.contains('\\')) {
                    throw IOException(context.getString(R.string.error_vulkan_driver_meta_no_library))
                }
                if (!File(temp, library).isFile) {
                    throw IOException(
                        context.getString(R.string.error_vulkan_driver_meta_library_missing, library)
                    )
                }

                val target = File(root, folderName)
                val backup = File(root, REPLACED_PREFIX + folderName)
                deleteTree(backup)
                if (target.exists() && !target.renameTo(backup)) {
                    throw IOException(
                        context.getString(R.string.error_vulkan_driver_replace_failed, folderName)
                    )
                }
                if (!temp.renameTo(target)) {
                    if (backup.exists()) backup.renameTo(target)
                    throw IOException(
                        context.getString(R.string.error_vulkan_driver_install_failed, folderName)
                    )
                }
                deleteTree(backup)
                return readDriver(target)
                    ?: throw IOException(context.getString(R.string.error_vulkan_driver_invalid_installed))
            } catch (t: Throwable) {
                deleteTree(temp)
                if (t is IOException) throw t
                throw IOException(
                    context.getString(
                        R.string.error_vulkan_driver_zip_read_failed,
                        t.message ?: t.javaClass.simpleName
                    ),
                    t
                )
            }
        }
    }

    private fun unpack(context: Context, input: InputStream, dest: File): JSONObject {
        var files = 0
        var totalBytes = 0L
        var metaBytes: ByteArray? = null
        ZipInputStream(input).use { zip ->
            while (true) {
                val entry = zip.nextEntry ?: break
                if (entry.isDirectory) continue
                // Flatten paths so zip entries cannot escape the install directory.
                val name = File(entry.name.replace('\\', '/')).name
                if (name.isEmpty() || name.startsWith(".")) continue
                files++
                if (files > MAX_FILES) {
                    throw IOException(context.getString(R.string.error_vulkan_driver_too_many_files))
                }
                val outFile = File(dest, name)
                var size = 0L
                FileOutputStream(outFile).use { output ->
                    val buffer = ByteArray(8192)
                    while (true) {
                        val read = zip.read(buffer)
                        if (read < 0) break
                        size += read
                        totalBytes += read
                        if (size > MAX_BYTES || totalBytes > MAX_BYTES) {
                            throw IOException(context.getString(R.string.error_vulkan_driver_too_large))
                        }
                        output.write(buffer, 0, read)
                    }
                }
                if (name == "meta.json") {
                    if (size > MAX_META) {
                        throw IOException(context.getString(R.string.error_vulkan_driver_meta_too_large))
                    }
                    metaBytes = outFile.readBytes()
                }
            }
        }
        val data = metaBytes
            ?: throw IOException(context.getString(R.string.error_vulkan_driver_no_meta))
        return try {
            JSONObject(String(data, Charsets.UTF_8))
        } catch (_: JSONException) {
            throw IOException(context.getString(R.string.error_vulkan_driver_invalid_meta))
        }
    }

    private fun readDriver(dir: File): InstalledVulkanDriver? {
        val metaFile = File(dir, "meta.json")
        if (!metaFile.isFile) return null
        val meta = try {
            JSONObject(metaFile.readText())
        } catch (_: Throwable) {
            return null
        }
        val library = meta.optString("libraryName").trim()
        if (library.isEmpty() || library.contains('/') || library.contains('\\')) return null
        if (!File(dir, library).isFile) return null
        return InstalledVulkanDriver(
            folderName = dir.name,
            dir = dir,
            name = meta.optString("name").trim().ifEmpty { dir.name },
            version = meta.optString("driverVersion").trim(),
            author = meta.optString("author").trim(),
            libraryName = library
        )
    }

    private fun recover(root: File) {
        deleteTree(File(root, INSTALLING))
        root.listFiles()?.forEach { file ->
            if (file.isDirectory && file.name.startsWith(REPLACED_PREFIX)) {
                val original = File(root, file.name.removePrefix(REPLACED_PREFIX))
                if (original.exists()) {
                    deleteTree(file)
                } else {
                    file.renameTo(original)
                }
            }
        }
    }

    private fun sanitize(value: String): String =
        value.replace(Regex("[^A-Za-z0-9._-]+"), "_")
            .trimStart('.', '_')
            .take(64)

    private fun queryDisplayName(context: Context, uri: Uri): String? {
        return try {
            context.contentResolver
                .query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)
                ?.use { cursor ->
                    if (cursor.moveToFirst()) cursor.getString(0) else null
                }
        } catch (_: Throwable) {
            null
        }
    }

    private fun deleteTree(file: File) {
        if (!file.exists()) return
        if (file.isDirectory) file.listFiles()?.forEach { deleteTree(it) }
        file.delete()
    }
}
