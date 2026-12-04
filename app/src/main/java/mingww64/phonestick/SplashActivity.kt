package mingww64.phonestick

import android.content.Intent
import android.os.Bundle
import android.view.View
import androidx.appcompat.app.AppCompatActivity
import androidx.core.splashscreen.SplashScreen.Companion.installSplashScreen
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import mingww64.phonestick.databinding.ActivitySplashBinding

class SplashActivity : AppCompatActivity() {

    private lateinit var binding: ActivitySplashBinding

    /**
     * Root 检测是否已有结果。false 期间系统 splash 保持显示（挂起首帧），
     * 检测完成后：
     * - 有 Root：直接进 MainActivity，splash 随本 Activity 结束消失——
     *   正常路径只有"系统 splash（同图标同背景）→ 主界面"一次过渡；
     * - 无 Root：收起 splash，显示 Root Guard 卡片（错误态才换画面）。
     */
    private var rootChecked = false

    override fun onCreate(savedInstanceState: Bundle?) {
        // 必须在 setContentView 之前：installSplashScreen() 会同步应用
        // postSplashScreenTheme，Material 组件要靠这个主题才能 inflate。
        val splashScreen = installSplashScreen()
        super.onCreate(savedInstanceState)
        splashScreen.setKeepOnScreenCondition { !rootChecked }

        binding = ActivitySplashBinding.inflate(layoutInflater)
        setContentView(binding.root)

        binding.btnRetryRoot.setOnClickListener {
            checkRootAccess()
        }

        binding.btnExitApp.setOnClickListener {
            finish()
        }

        checkRootAccess()
    }

    private fun checkRootAccess() {
        binding.layoutCheckingRoot.visibility = View.VISIBLE
        binding.cardRootGuard.visibility = View.GONE

        lifecycleScope.launch(Dispatchers.IO) {
            val isRootGranted = UsbGadgetController.isRootAvailable()

            withContext(Dispatchers.Main) {
                if (isRootGranted) {
                    startActivity(Intent(this@SplashActivity, MainActivity::class.java))
                    finish()
                } else {
                    // 先切到错误态，再放行首帧：splash 收起时看到的是 Root Guard，
                    // 而不是检测中的转圈画面
                    binding.layoutCheckingRoot.visibility = View.GONE
                    binding.cardRootGuard.visibility = View.VISIBLE
                    rootChecked = true
                }
            }
        }
    }
}
