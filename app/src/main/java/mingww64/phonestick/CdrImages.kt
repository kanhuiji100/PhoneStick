package mingww64.phonestick

import android.content.Context
import android.media.MediaScannerConnection
import android.net.Uri
import android.util.Log
import com.topjohnwu.superuser.Shell
import java.io.File
import java.io.IOException
import java.util.concurrent.FutureTask

/** Sparse optical media and its persistent MMC metadata. Call on an IO thread. */
object CdrImages {
    private const val TAG = "CdrImages"
    private const val TOOL = "pscdrw"
    private const val GADGET = "pscdrw-gadget.sh"
    private const val BYTES_PER_MIB = 1024L * 1024L
    private const val SECTOR_BYTES = 2048L
    private const val MAX_BYTES = 0xFFFFFFFFL * SECTOR_BYTES
    const val MAX_MIB = MAX_BYTES / BYTES_PER_MIB

    data class Result(val success: Boolean, val message: String = "", val freedBytes: Long = 0, val usedBytes: Long = 0)
    data class Status(val path: String? = null, val error: String? = null, val needsRecovery: Boolean = false)

    fun isImage(path: String): Boolean = path.endsWith(".cdr", ignoreCase = true)
    fun isSidecar(path: String): Boolean = path.endsWith(".cdr.meta", ignoreCase = true)

    fun isValidName(name: String): Boolean = name.isNotBlank() && name != "." && name != ".." &&
        name.none { it == '/' || it == '\\' || it.isISOControl() }

    fun managedPath(path: String): String? {
        val raw = ImageStore.toRawPath(path)
        val file = File(raw)
        return raw.takeIf { file.parent == ImageStore.RAW_DIR && isImage(file.name) && isValidName(file.name) }
    }

    fun status(context: Context): Status = try {
        val result = run(gadgetCommand(context, "status"))
        val path = result.out.filter {
            File(it).isAbsolute && isImage(it) && it.none(Char::isISOControl)
        }.singleOrNull()?.let(ImageStore::toRawPath)
        when {
            result.isSuccess && path != null -> Status(path = path)
            result.code == 1 -> Status()
            else -> {
                Log.w(TAG, "CD-RW status exit=${result.code}, stdout=${result.out}, stderr=${result.err}")
                val error = if (result.isSuccess) context.getString(R.string.cdr_invalid_status_result) else errorText(context, result)
                Status(error = error, needsRecovery = result.code == 2 || result.isSuccess)
            }
        }
    } catch (e: Exception) {
        Status(error = exceptionText(context, e))
    }

    fun start(context: Context, path: String): Result = execute(context) {
        val raw = managedPath(path) ?: return@execute invalidImage(context)
        if (!isRegularFile(raw)) return@execute invalidImage(context)
        val binary = asset(context, TOOL)
        result(context, run(gadgetCommand(context, "start", binary, raw)))
    }

    fun stop(context: Context): Result = execute(context) {
        result(context, run(gadgetCommand(context, "stop")))
    }

    fun create(context: Context, name: String, sizeMib: Long): Result = execute(context) {
        if (!isValidName(name) || !isImage(name) || name.length == 4) {
            return@execute invalidImage(context)
        }
        if (sizeMib !in 1..MAX_MIB) {
            return@execute Result(false, context.getString(R.string.cdr_invalid_capacity, MAX_MIB))
        }
        synchronized(UsbGadgetController) {
            if (!ImageStore.ensureDir()) return@synchronized invalidImage(context)
            val raw = "${ImageStore.RAW_DIR}/$name"
            if (destinationExists(raw)) return@synchronized nameConflict(context)
            val created = result(context, tool(context, "create", raw, (sizeMib * BYTES_PER_MIB).toString()))
            if (created.success) refreshFile(context, raw)
            created
        }
    }

    fun erase(context: Context, path: String): Result = offline(context, path) { raw ->
        val erased = result(context, tool(context, "erase", raw))
        if (erased.success) refreshFile(context, raw)
        erased
    }

    fun reclaim(context: Context, path: String): Result = offline(context, path) { raw ->
        val reclaimed = tool(context, "reclaim", raw)
        if (!reclaimed.isSuccess) return@offline result(context, reclaimed)
        val freed = reclaimed.out.filter(String::isNotBlank).singleOrNull()?.trim()?.toLongOrNull()?.takeIf { it >= 0 }
            ?: return@offline Result(false, context.getString(R.string.cdr_invalid_reclaim_result))
        Result(true, freedBytes = freed, usedBytes = ImageStore.query(raw).usedBytes)
    }

    fun delete(context: Context, path: String): Result = offline(context, path) { raw ->
        // The daemon uses the same file lock, even if the ROM detached its USB function.
        val image = quote(raw)
        val meta = quote(sidecar(raw))
        val deleted = run("( flock -n 8 8>&8 || exit 3; rm -f $image && rm -f $meta ) 8<$image")
        if (deleted.code == 3) return@offline Result(false, context.getString(R.string.cdr_unmount_first))
        scanFile(context, raw)
        result(context, deleted)
    }

    fun importImage(context: Context, uri: Uri, localPath: String?, name: String): Result = execute(context) {
        if (!isValidName(name) || !isImage(name) || name.length == 4) return@execute invalidImage(context)
        if (!ImageStore.ensureDir()) return@execute invalidImage(context)
        val raw = "${ImageStore.RAW_DIR}/$name"
        val source = localPath?.let { publicDocumentPath(uri, it) }
        if (source == raw && isRegularFile(raw)) return@execute Result(true)
        if (destinationExists(raw)) return@execute nameConflict(context)

        val temporary = run("mktemp ${quote("${ImageStore.RAW_DIR}/.cdr-import.XXXXXXXX")}")
        if (!temporary.isSuccess) return@execute result(context, temporary)
        val stage = temporary.out.singleOrNull()?.takeIf { it.startsWith("${ImageStore.RAW_DIR}/.cdr-import.") }
            ?: return@execute Result(false, context.getString(R.string.cdr_operation_failed))
        try {
            val copied = if (source != null) {
                result(context, tool(context, "import", stage, source))
            } else {
                importFromUri(context, uri, stage)
            }
            if (!copied.success) return@execute copied

            val size = ImageStore.query(stage).size
            if (size !in SECTOR_BYTES..MAX_BYTES || size % SECTOR_BYTES != 0L) {
                return@execute Result(false, context.getString(R.string.cdr_import_bad_size))
            }
            synchronized(UsbGadgetController) {
                if (destinationExists(raw)) return@synchronized nameConflict(context)
                // Publish a complete image with a no-overwrite hard link on the same filesystem.
                ImageStore.makeReadable(stage)
                val published = run("ln -T ${quote(stage)} ${quote(raw)}")
                if (!published.isSuccess) return@synchronized result(context, published)
                scanFile(context, raw)
                Result(true)
            }
        } finally {
            run("rm -f ${quote(stage)}")
        }
    }

    private fun publicDocumentPath(uri: Uri, path: String): String? {
        // A third-party provider supplies bytes through SAF, never a path for root to open.
        if (uri.authority !in setOf(
                "com.android.externalstorage.documents",
                "com.android.providers.downloads.documents",
                "com.android.providers.media.documents"
            )
        ) return null
        val raw = ImageStore.toRawPath(path)
        return raw.takeIf {
            (it.startsWith("/data/media/0/") || it.startsWith("/storage/") || it.startsWith("/mnt/media_rw/")) &&
                it.split('/').none { segment -> segment == "." || segment == ".." || segment.any(Char::isISOControl) }
        }
    }

    private fun importFromUri(context: Context, uri: Uri, stage: String): Result {
        val input = context.contentResolver.openInputStream(uri) ?: return invalidImage(context)
        input.use { source ->
            // Give binary stdin a separate root process and drain diagnostic output while it runs.
            val process = ProcessBuilder("su", "-c", toolCommand(context, "import", stage))
                .redirectErrorStream(true)
                .start()
            val diagnostics = FutureTask { process.inputStream.bufferedReader().use { it.readText() } }
            Thread(diagnostics, "CD-RW import diagnostics").apply {
                isDaemon = true
                start()
            }
            try {
                val copy = runCatching {
                    process.outputStream.use { output -> source.copyTo(output, bufferSize = 256 * 1024) }
                }
                val code = process.waitFor()
                val output = diagnostics.get().trim()
                if (code != 0 && output.isNotEmpty()) return Result(false, output)
                copy.getOrThrow()
                return if (code == 0) Result(true) else Result(false, context.getString(R.string.cdr_command_failed, code))
            } finally {
                process.destroy()
            }
        }
    }

    private fun offline(context: Context, path: String, action: (String) -> Result): Result = execute(context) {
        synchronized(UsbGadgetController) {
            val raw = managedPath(path) ?: return@synchronized invalidImage(context)
            val mounted = status(context)
            if (mounted.error != null) {
                return@synchronized Result(false, context.getString(R.string.cdr_status_check_failed, mounted.error))
            }
            if (mounted.path != null && isSameFile(raw, mounted.path)) {
                return@synchronized Result(false, context.getString(R.string.cdr_unmount_first))
            }
            if (!isRegularFile(raw)) return@synchronized invalidImage(context)
            action(raw)
        }
    }

    private fun isSameFile(first: String, second: String): Boolean = first == second ||
        run("[ ${quote(first)} -ef ${quote(second)} ]").isSuccess

    private fun isRegularFile(path: String): Boolean {
        val image = quote(path)
        val meta = quote(sidecar(path))
        return run("[ -f $image ] && [ ! -L $image ] && [ ! -L $meta ] && { [ ! -e $meta ] || [ -f $meta ]; }")
            .isSuccess
    }

    private fun destinationExists(path: String): Boolean = listOf(path, sidecar(path)).any { file ->
        run("[ -e ${quote(file)} ] || [ -L ${quote(file)} ]").isSuccess
    }

    private fun sidecar(path: String): String = "$path.meta"

    private fun refreshFile(context: Context, raw: String) {
        ImageStore.makeReadable(raw)
        scanFile(context, raw)
    }

    private fun scanFile(context: Context, raw: String) {
        runCatching { MediaScannerConnection.scanFile(context, arrayOf(ImageStore.toUserPath(raw)), null, null) }
            .onFailure { Log.w(TAG, "Cannot update MediaStore for $raw", it) }
    }

    private val extracted = mutableSetOf<String>()

    @Synchronized
    private fun asset(context: Context, name: String): String {
        val target = File(context.filesDir, name)
        if (name in extracted && target.isFile) return target.absolutePath
        val stage = File.createTempFile(".$name.", null, context.filesDir)
        try {
            context.assets.open(name).use { input ->
                stage.outputStream().use { output -> input.copyTo(output) }
            }
            if (stage.length() == 0L || !stage.setExecutable(true, true) || !stage.renameTo(target)) {
                throw IOException(context.getString(R.string.cdr_asset_failed, name))
            }
            extracted.add(name)
            return target.absolutePath
        } finally {
            stage.delete()
        }
    }

    private fun tool(context: Context, vararg args: String): Shell.Result = run(toolCommand(context, *args))

    private fun toolCommand(context: Context, vararg args: String): String =
        (listOf(asset(context, TOOL)) + args).joinToString(" ", transform = ::quote)

    private fun gadgetCommand(context: Context, vararg args: String): String =
        (listOf("/system/bin/sh", asset(context, GADGET)) + args).joinToString(" ") { quote(it) }

    private fun quote(arg: String): String = "'${arg.replace("'", "'\\''")}'"

    private fun run(command: String): Shell.Result = Shell.cmd(command).to(mutableListOf(), mutableListOf()).exec()

    private fun result(context: Context, result: Shell.Result): Result =
        if (result.isSuccess) Result(true) else Result(false, errorText(context, result))

    private fun errorText(context: Context, result: Shell.Result): String =
        (result.err + result.out).joinToString("\n").trim().ifEmpty {
            context.getString(R.string.cdr_command_failed, result.code)
        }

    private fun exceptionText(context: Context, e: Exception): String {
        Log.e(TAG, "Optical media operation failed", e)
        return e.localizedMessage ?: context.getString(R.string.cdr_operation_failed)
    }

    private fun execute(context: Context, action: () -> Result): Result = try {
        if (UsbGadgetController.isRootAvailable()) action() else Result(false, context.getString(R.string.cdr_root_required))
    } catch (e: Exception) {
        Result(false, exceptionText(context, e))
    }

    private fun invalidImage(context: Context): Result = Result(false, context.getString(R.string.cdr_invalid_image))
    private fun nameConflict(context: Context): Result = Result(false, context.getString(R.string.cdr_name_conflict))
}
