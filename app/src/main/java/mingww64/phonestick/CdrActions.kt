package mingww64.phonestick

import android.content.Context
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File

object CdrActions {
    fun confirmErase(context: Context, images: List<File>, erase: () -> Unit) {
        MaterialAlertDialogBuilder(context)
            .setTitle(R.string.cdr_erase)
            .setMessage(context.getString(R.string.cdr_erase_confirm, images.joinToString("\n") { it.name }))
            .setPositiveButton(R.string.cdr_erase) { _, _ -> erase() }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    fun reclaimMessage(context: Context, result: CdrImages.Result): String = when {
        !result.success -> context.getString(R.string.image_reclaim_failed, result.message)
        result.freedBytes == 0L -> context.getString(R.string.image_reclaim_none)
        else -> context.getString(
            R.string.image_reclaim_done,
            ImageStore.formatSize(result.freedBytes),
            ImageStore.formatSize(result.usedBytes)
        )
    }
}
