package mingww64.phonestick

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.util.Log
import android.view.View
import com.google.android.material.snackbar.Snackbar
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import mingww64.phonestick.databinding.ActivityMainBinding
import java.io.File

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private var selectedImagePath: String = ""
    private var isCurrentlyMounted = false
    private var opticalMountedPath: String? = null
    private var opticalStatusError: String? = null
    private var opticalNeedsRecovery = false
    private var isLoading = false
    private var latestStatusRequest = 0

    /** 缓存的大小，来自 root shell 的 stat，避免 UI 线程做 IO */
    private var selectedSizeBytes: Long = 0L

    /** 缓存的实际占用（稀疏镜像 < 逻辑大小） */
    private var selectedUsedBytes: Long = 0L

    private val selectImageLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            val path = result.data?.getStringExtra("path") ?: ""
            val autoMount = result.data?.getBooleanExtra("auto_mount", false) ?: false

            Log.d("MainActivity", "selectImageLauncher path=$path, autoMount=$autoMount")

            if (path.isNotEmpty()) {
                selectedImagePath = path
                selectedSizeBytes = 0L
                selectedUsedBytes = 0L
                saveSelectedImagePath(path)
                updateUi()
                refreshStatus()

                if (autoMount) {
                    mountSelectedImage()
                }
            } else {
                selectedImagePath = ""
                selectedSizeBytes = 0L
                selectedUsedBytes = 0L
                saveSelectedImagePath("")
                refreshStatus()
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        // Load saved image path
        selectedImagePath = getSharedPreferences("phonestick", MODE_PRIVATE)
            .getString("last_image_path", "") ?: ""

        setupListeners()
        updateUi()
    }

    override fun onResume() {
        super.onResume()
        refreshStatus()
        // 浏览页退出时会异步把 U 盘挂回去（umount 本地挂载 → 等 400ms → 写 LUN，
        // mountImage 内部还要轮询 LUN 节点最多 5s），状态查询通常跑在它前面，
        // 会看到"未挂载"。这里补两次延迟刷新，覆盖这条异步链路的耗时。
        binding.root.postDelayed({ if (!isFinishing) refreshStatus() }, 1500)
        binding.root.postDelayed({ if (!isFinishing) refreshStatus() }, 5000)
    }

    private fun setupListeners() {
        binding.topAppBar.setOnMenuItemClickListener { menuItem ->
            when (menuItem.itemId) {
                R.id.menu_licenses -> {
                    startActivity(Intent(this, LicenseActivity::class.java))
                    true
                }
                R.id.menu_browse_files -> {
                    openImageBrowser()
                    true
                }
                R.id.menu_cdr_erase -> {
                    val file = File(selectedImagePath)
                    CdrActions.confirmErase(this, listOf(file)) { maintainCdr(file, erase = true) }
                    true
                }
                R.id.menu_cdr_reclaim -> {
                    maintainCdr(File(selectedImagePath), erase = false)
                    true
                }
                else -> false
            }
        }

        binding.btnSelectImage.setOnClickListener {
            openImageChooser()
        }

        binding.cardSelectedImage.setOnClickListener {
            openImageChooser()
        }

        binding.btnMount.setOnClickListener {
            if (selectedImagePath.isEmpty()) {
                Snackbar.make(binding.root, R.string.file_picker_nofile, Snackbar.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            mountSelectedImage()
        }

        binding.btnUnmount.setOnClickListener {
            unmountGadget()
        }
    }

    /** 直接浏览当前选中镜像里的文件；镜像正被 LUN 占用时，浏览页会引导先卸载 */
    private fun openImageBrowser() {
        if (selectedImagePath.isEmpty()) {
            Snackbar.make(binding.root, R.string.file_picker_nofile, Snackbar.LENGTH_SHORT).show()
            return
        }
        startActivity(
            Intent(this, ImageBrowserActivity::class.java)
                .putExtra(ImageBrowserActivity.EXTRA_IMAGE_PATH, selectedImagePath)
        )
    }

    private fun openImageChooser() {
        val intent = Intent(this, ImageChooserActivity::class.java).apply {
            putExtra("selected_path", selectedImagePath)
        }
        selectImageLauncher.launch(intent)
    }

    private fun refreshStatus(afterOpticalMount: Boolean = false) {
        if (isLoading && !afterOpticalMount) return
        val request = ++latestStatusRequest
        val previousPath = selectedImagePath
        lifecycleScope.launch {
            val (status, path, info) = withContext(Dispatchers.IO) {
                val context = this@MainActivity
                var status = UsbGadgetController.getMountStatus(context)
                if (afterOpticalMount) {
                    // The ROM can briefly reset the UDC or remove the interface during enumeration.
                    for (attempt in 1..12) {
                        if (status.isRewritableCd) break
                        delay(500)
                        status = UsbGadgetController.getMountStatus(context)
                    }
                }
                var path = previousPath.ifEmpty { ImageStore.toUserPath(status.currentFile) }
                val info = if (path.isNotEmpty() && !path.startsWith("content://")) ImageStore.query(path) else null
                if (info != null && !info.exists) path = ""
                Triple(status, path, info)
            }
            if (request != latestStatusRequest || previousPath != selectedImagePath) return@launch
            if (path != previousPath) saveSelectedImagePath(path)
            selectedImagePath = path
            selectedSizeBytes = info?.size ?: 0L
            selectedUsedBytes = info?.usedBytes ?: 0L
            isCurrentlyMounted = status.isMounted
            opticalMountedPath = status.currentFile.takeIf { status.isRewritableCd }
            opticalStatusError = status.opticalError
            opticalNeedsRecovery = status.opticalNeedsRecovery

            val statusLabel = when {
                status.isRewritableCd -> R.string.cdr_status_mounted
                status.opticalNeedsRecovery -> R.string.cdr_status_unknown
                status.isMounted -> R.string.status_mounted
                CdrImages.isImage(path) && status.opticalError != null -> R.string.cdr_status_unknown
                else -> R.string.status_unmounted
            }
            binding.tvStatusBadge.setText(statusLabel)
            val color = if (status.isMounted) R.color.status_mounted else R.color.status_unmounted
            binding.tvStatusBadge.setTextColor(ContextCompat.getColor(this@MainActivity, color))
            binding.tvLunInfo.text = when {
                status.isRewritableCd -> getString(R.string.cdr_mounted_image, File(status.currentFile).name)
                statusLabel == R.string.cdr_status_unknown -> getString(R.string.cdr_status_check_failed, status.opticalError.orEmpty())
                else -> getString(R.string.status_lun_path, status.lunPath.ifEmpty { "None" })
            }
            if (afterOpticalMount) setLoading(false)
            updateUi()
        }
    }

    private fun updateUi() {
        val hasSelectedImage = selectedImagePath.isNotEmpty()

        if (hasSelectedImage) {
            if (selectedImagePath.startsWith("content://")) {
                val decoded = Uri.decode(selectedImagePath)
                var rawName = decoded.substringAfterLast('/').substringAfterLast("%3F").substringAfterLast('?')
                if (rawName.contains(':')) {
                    rawName = rawName.substringAfterLast(':')
                }
                binding.tvSelectedFileName.text = if (rawName.isNotBlank()) rawName else "导入的文档"
                binding.tvSelectedPath.text = decoded
            } else {
                val file = File(selectedImagePath)
                binding.tvSelectedFileName.text = file.name
                // 大小已经在 IO 线程查好并缓存，UI 线程不再做 shell 查询
                val sizeStr = ImageStore.formatSizeWithUsage(selectedSizeBytes, selectedUsedBytes)
                val dir = ImageStore.toUserPath(file.parent ?: "")
                binding.tvSelectedPath.text = "$sizeStr • $dir"
            }
        } else {
            binding.tvSelectedFileName.text = getString(R.string.file_picker_nofile)
            binding.tvSelectedPath.text = ""
        }

        updateFadedState(isMounted = isCurrentlyMounted, hasSelectedImage = hasSelectedImage)
    }

    private fun updateFadedState(isMounted: Boolean, hasSelectedImage: Boolean) {
        val optical = CdrImages.isImage(selectedImagePath)
        val opticalUnknown = opticalNeedsRecovery || (optical && opticalStatusError != null && !isMounted)
        val settingsEnabled = !isLoading && hasSelectedImage && !isMounted
        val menu = binding.topAppBar.menu
        val canMaintain = optical && !isLoading && opticalStatusError == null &&
            ImageStore.toRawPath(selectedImagePath) != opticalMountedPath

        menu.findItem(R.id.menu_browse_files).isVisible = !optical
        menu.findItem(R.id.menu_browse_files).isEnabled = !isLoading
        menu.findItem(R.id.menu_cdr_erase).isVisible = optical
        menu.findItem(R.id.menu_cdr_erase).isEnabled = canMaintain
        menu.findItem(R.id.menu_cdr_reclaim).isVisible = optical
        menu.findItem(R.id.menu_cdr_reclaim).isEnabled = canMaintain
        binding.layoutDiskSettings.visibility = if (optical) View.GONE else View.VISIBLE
        binding.tvCdrSettings.visibility = if (optical) View.VISIBLE else View.GONE
        binding.btnMount.setText(if (optical) R.string.cdr_mount_action else R.string.host_serve)
        val opticalUnmount = opticalMountedPath != null || opticalUnknown || (!isMounted && optical)
        binding.btnUnmount.setText(if (opticalUnmount) R.string.cdr_unmount_action else R.string.host_disable)
        binding.btnSelectImage.isEnabled = !isLoading
        binding.cardSelectedImage.isEnabled = !isLoading
        setElementState(binding.btnMount, settingsEnabled && !opticalUnknown)
        setElementState(binding.btnUnmount, !isLoading && (isMounted || opticalUnknown))
        setElementState(binding.switchReadOnly, settingsEnabled)
        setElementState(binding.switchCdrom, settingsEnabled)
    }

    private fun setElementState(view: View, isEnabled: Boolean) {
        view.isEnabled = isEnabled
        val targetAlpha = if (isEnabled) 1.0f else 0.4f
        view.animate().alpha(targetAlpha).setDuration(200).start()
    }

    private fun mountSelectedImage() {
        if (isLoading) return
        val path = selectedImagePath
        val readOnly = binding.switchReadOnly.isChecked
        val cdrom = binding.switchCdrom.isChecked

        setLoading(true)

        lifecycleScope.launch(Dispatchers.IO) {
            val (success, message) = UsbGadgetController.mountImage(this@MainActivity, path, readOnly, cdrom)
            withContext(Dispatchers.Main) {
                val afterOpticalMount = success && CdrImages.isImage(path)
                if (!afterOpticalMount) setLoading(false)
                if (success) {
                    Snackbar.make(binding.root, message, Snackbar.LENGTH_LONG).show()
                } else {
                    MaterialAlertDialogBuilder(this@MainActivity)
                        .setTitle("挂载失败")
                        .setMessage(message)
                        .setPositiveButton(android.R.string.ok, null)
                        .show()
                }
                refreshStatus(afterOpticalMount)
            }
        }
    }

    private fun unmountGadget() {
        if (isLoading) return
        setLoading(true)

        lifecycleScope.launch(Dispatchers.IO) {
            val (success, message) = UsbGadgetController.unmountImage(this@MainActivity)
            withContext(Dispatchers.Main) {
                setLoading(false)
                if (success) {
                    Snackbar.make(binding.root, message, Snackbar.LENGTH_SHORT).show()
                } else {
                    MaterialAlertDialogBuilder(this@MainActivity)
                        .setTitle("卸载失败")
                        .setMessage(message)
                        .setPositiveButton(android.R.string.ok, null)
                        .show()
                }
                refreshStatus()
            }
        }
    }

    private fun maintainCdr(file: File, erase: Boolean) {
        if (isLoading) return
        val title = if (erase) R.string.cdr_erase else R.string.cdr_reclaim
        val progress = if (erase) R.string.cdr_erase_running else R.string.cdr_reclaim_running
        setLoading(true)
        val dialog = MaterialAlertDialogBuilder(this)
            .setTitle(title)
            .setMessage(progress)
            .setCancelable(false)
            .show()
        lifecycleScope.launch {
            val context = this@MainActivity
            val result = withContext(Dispatchers.IO) {
                if (erase) CdrImages.erase(context, file.path) else CdrImages.reclaim(context, file.path)
            }
            dialog.dismiss()
            setLoading(false)
            refreshStatus()
            val message = if (erase) {
                if (result.success) getString(R.string.cdr_erase_done) else result.message
            } else CdrActions.reclaimMessage(context, result)
            if (result.success) {
                Snackbar.make(binding.root, message, Snackbar.LENGTH_LONG).show()
            } else {
                MaterialAlertDialogBuilder(context).setTitle(title).setMessage(message)
                    .setPositiveButton(android.R.string.ok, null).show()
            }
        }
    }

    private fun setLoading(isLoading: Boolean) {
        if (isLoading) ++latestStatusRequest
        this.isLoading = isLoading
        binding.progressIndicator.visibility = if (isLoading) View.VISIBLE else View.GONE
        updateFadedState(isCurrentlyMounted, selectedImagePath.isNotEmpty())
    }

    private fun saveSelectedImagePath(path: String) {
        getSharedPreferences("phonestick", MODE_PRIVATE)
            .edit()
            .putString("last_image_path", path)
            .apply()
    }
}
