package org.windowsios.android

import android.graphics.Color as AndroidColor
import androidx.activity.compose.setContent
import androidx.appcompat.app.AppCompatActivity
import androidx.compose.foundation.background
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import top.yukonga.miuix.kmp.basic.BasicComponent
import top.yukonga.miuix.kmp.basic.Button
import top.yukonga.miuix.kmp.basic.ButtonDefaults
import top.yukonga.miuix.kmp.basic.Card
import top.yukonga.miuix.kmp.basic.CardDefaults
import top.yukonga.miuix.kmp.basic.CircularProgressIndicator
import top.yukonga.miuix.kmp.basic.HorizontalDivider
import top.yukonga.miuix.kmp.basic.Icon
import top.yukonga.miuix.kmp.basic.LinearProgressIndicator
import top.yukonga.miuix.kmp.basic.NavigationBar
import top.yukonga.miuix.kmp.basic.NavigationBarItem
import top.yukonga.miuix.kmp.basic.Scaffold
import top.yukonga.miuix.kmp.basic.Surface
import top.yukonga.miuix.kmp.basic.Text
import top.yukonga.miuix.kmp.basic.TextField
import top.yukonga.miuix.kmp.theme.MiuixTheme
import top.yukonga.miuix.kmp.theme.darkColorScheme
import top.yukonga.miuix.kmp.theme.lightColorScheme
import top.yukonga.miuix.kmp.utils.PressFeedbackType
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.vectorResource
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.view.WindowCompat
import androidx.navigationevent.compose.LocalNavigationEventDispatcherOwner
import java.util.Locale
import java.util.function.Consumer

class HomeUiState {
    var dialog by mutableStateOf<HomeDialogModel?>(null)
    var page by mutableIntStateOf(0)
    var busy by mutableStateOf(false)
    var checkingGunyah by mutableStateOf(false)
    var memory by mutableStateOf("4096")
    var cores by mutableStateOf("4")
    var jit by mutableStateOf("512")
    var memoryHint by mutableStateOf("")
    var memoryError by mutableStateOf<String?>(null)
    var coresError by mutableStateOf<String?>(null)
    var jitError by mutableStateOf<String?>(null)
    var hasDisk by mutableStateOf(false)
    var diskSize by mutableStateOf("")
    var status by mutableStateOf("")
    var gpuLabel by mutableStateOf("")
    var refreshHz by mutableIntStateOf(120)
    var affinityLabel by mutableStateOf("")
    var overlayGranted by mutableStateOf(false)
}

fun installHome(activity: AppCompatActivity, state: HomeUiState, action: Consumer<String>) {
    WindowCompat.setDecorFitsSystemWindows(activity.window, false)
    activity.setContent {
        val dark = isSystemInDarkTheme()
        SideEffect {
            activity.window.statusBarColor = AndroidColor.TRANSPARENT
            activity.window.navigationBarColor = AndroidColor.TRANSPARENT
            WindowCompat.getInsetsController(activity.window, activity.window.decorView).apply {
                isAppearanceLightStatusBars = !dark
                isAppearanceLightNavigationBars = !dark
            }
        }
        CompositionLocalProvider(LocalNavigationEventDispatcherOwner provides activity) {
            HomeTheme(dark) { HomeScreen(state, action::accept) }
        }
    }
}

@Composable
private fun HomeTheme(dark: Boolean = isSystemInDarkTheme(), content: @Composable () -> Unit) {
    val colors = if (dark) darkColorScheme() else lightColorScheme()
    MiuixTheme(colors = colors, content = content)
}

@Composable
private fun HomeScreen(state: HomeUiState, action: (String) -> Unit) {
    val titles = listOf("虚拟机", "硬件", "设置")
    val icons = listOf(R.drawable.ic_home_vm, R.drawable.ic_home_hardware, R.drawable.ic_home_settings)
    val scrollStates = List(3) { rememberScrollState() }
    Scaffold(
        containerColor = MiuixTheme.colorScheme.surface,
        contentWindowInsets = WindowInsets.safeDrawing,
        bottomBar = {
            Column {
                NavigationBar(color = MiuixTheme.colorScheme.surface) {
                    titles.forEachIndexed { index, title ->
                        NavigationBarItem(
                            selected = state.page == index,
                            onClick = { state.page = index },
                            icon = ImageVector.vectorResource(icons[index]),
                            label = title
                        )
                    }
                }
            }
        }
    ) { padding ->
        Column(Modifier.fillMaxSize().padding(padding)) {
            if (state.busy) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
                SelectionContainer {
                    Text(state.status, Modifier.padding(horizontal = 24.dp, vertical = 12.dp),
                        style = MiuixTheme.textStyles.footnote1)
                }
            }
            Column(
                Modifier.fillMaxSize().verticalScroll(scrollStates[state.page])
                    .padding(horizontal = 24.dp).padding(top = 24.dp, bottom = 28.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp)
            ) {
                when (state.page) {
                    0 -> VirtualMachinePage(state, action)
                    1 -> HardwarePage(state, action)
                    else -> SettingsPage(state, action)
                }
            }
        }
        HomeDialogs(state)
    }
}

@Composable
private fun PageHeader(eyebrow: String, title: String, description: String) {
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        Text(eyebrow, color = MiuixTheme.colorScheme.primary, fontSize = 11.sp,
            letterSpacing = 2.sp, fontWeight = FontWeight.SemiBold)
        Text(title, fontSize = 30.sp, fontWeight = FontWeight.SemiBold, letterSpacing = (-1).sp)
        Text(description, color = MiuixTheme.colorScheme.onSurfaceVariantSummary, fontSize = 14.sp)
    }
}

@Composable
private fun SectionTitle(title: String) {
    Text(title, Modifier.padding(top = 12.dp), fontSize = 17.sp, fontWeight = FontWeight.SemiBold)
}

@Composable
private fun Panel(content: @Composable ColumnScope.() -> Unit) {
    Card(
        modifier = Modifier.fillMaxWidth(),
        cornerRadius = 22.dp,
        insideMargin = PaddingValues(0.dp),
        colors = CardDefaults.defaultColors(color = MiuixTheme.colorScheme.surfaceContainer)
    ) {
        Column(Modifier.fillMaxWidth().padding(18.dp), verticalArrangement = Arrangement.spacedBy(8.dp),
            content = content)
    }
}

@Composable
private fun VirtualMachinePage(state: HomeUiState, action: (String) -> Unit) {
    PageHeader("WINDOWS ARM64", "你的工作空间", "熟悉的桌面，随身开启。")
    Spacer(Modifier.height(4.dp))
    Surface(shape = RoundedCornerShape(28.dp), color = Color.Transparent) {
        Column(
            Modifier.fillMaxWidth().background(Brush.linearGradient(
                listOf(Color(0xFF122954), Color(0xFF16458A), Color(0xFF2875D8))))
                .padding(24.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp)
        ) {
            Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                Text("本地虚拟机 · ARM64", Modifier.weight(1f), color = Color(0xFFC3D7FF), fontSize = 12.sp)
                Surface(shape = RoundedCornerShape(20.dp), color = Color.White.copy(alpha = 0.14f)) {
                    Text(if (state.hasDisk) "镜像已导入" else "待添加镜像",
                        Modifier.padding(horizontal = 10.dp, vertical = 6.dp), color = Color.White, fontSize = 11.sp)
                }
            }
            Spacer(Modifier.height(14.dp))
            WindowsMark()
            Spacer(Modifier.height(12.dp))
            Text("Windows", color = Color.White, fontSize = 34.sp, fontWeight = FontWeight.SemiBold)
            Text(if (state.hasDisk) "RAW 系统盘 · ${state.diskSize}" else "导入系统盘，配置你的 Windows。",
                color = Color(0xFFC3D7FF), fontSize = 13.sp)
            Spacer(Modifier.height(8.dp))
            Button(
                onClick = { action("start") }, enabled = !state.busy,
                modifier = Modifier.fillMaxWidth().height(54.dp), cornerRadius = 16.dp,
                colors = ButtonDefaults.buttonColors(color = Color.White, contentColor = Color(0xFF153974))
            ) {
                Text("▶", fontSize = 14.sp)
                Spacer(Modifier.width(10.dp))
                Text(stringResource(R.string.start_windows), fontSize = 16.sp)
            }
        }
    }
    Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
        val memory = state.memory.toLongOrNull()?.let { String.format(Locale.getDefault(), "%.1f GiB", it / 1024.0) } ?: "—"
        listOf("内存" to memory, "CPU" to "${state.cores} 核", "JIT 缓存" to "${state.jit} MiB").forEach { (label, value) ->
            Surface(Modifier.weight(1f), shape = RoundedCornerShape(18.dp),
                color = MiuixTheme.colorScheme.surfaceContainer) {
                Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    Text(label, color = MiuixTheme.colorScheme.onSurfaceVariantSummary, fontSize = 11.sp)
                    Text(value, fontSize = 15.sp, fontWeight = FontWeight.Medium)
                }
            }
        }
    }
    SectionTitle("快捷访问")
    Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        QuickAction("浏览硬盘", R.drawable.ic_home_disk, Modifier.weight(1f), !state.busy) { action("browse") }
        QuickAction("运行快照", R.drawable.ic_home_restore, Modifier.weight(1f), !state.busy) { action("live-snapshots") }
    }
    ActionRow(stringResource(R.string.system_snapshots), "管理系统盘快照", !state.busy) { action("snapshots") }
    SectionTitle("磁盘管理")
    Panel {
        Hint("导入已有系统，或从一块空白磁盘开始。")
        ActionRow(stringResource(R.string.import_disk), enabled = !state.busy) { action("import-disk") }
        ActionRow(stringResource(R.string.create_disk), enabled = !state.busy) { action("create-disk") }
        ActionRow(stringResource(R.string.export_disk), enabled = !state.busy) { action("export") }
        Hint(stringResource(R.string.export_migration_hint))
    }
}

@Composable
private fun WindowsMark() {
    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
        repeat(2) {
            Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                repeat(2) { Box(Modifier.size(32.dp).background(Color(0xFFE0EEFF))) }
            }
        }
    }
}

@Composable
private fun QuickAction(title: String, icon: Int, modifier: Modifier, enabled: Boolean, onClick: () -> Unit) {
    Card(onClick = if (enabled) onClick else null, modifier = modifier, cornerRadius = 18.dp,
        insideMargin = PaddingValues(0.dp), pressFeedbackType = PressFeedbackType.Sink,
        colors = CardDefaults.defaultColors(color = MiuixTheme.colorScheme.surfaceContainer)) {
        Row(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 20.dp),
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            Icon(painterResource(icon), null, Modifier.size(22.dp))
            Text(title, fontSize = 14.sp, fontWeight = FontWeight.Medium)
        }
    }
}

@Composable
private fun ActionRow(title: String, detail: String? = null, enabled: Boolean = true, onClick: () -> Unit) {
    BasicComponent(modifier = Modifier.fillMaxWidth(), title = title, summary = detail,
        enabled = enabled, onClick = onClick, insideMargin = PaddingValues(horizontal = 8.dp, vertical = 14.dp),
        endActions = { Text("›", color = MiuixTheme.colorScheme.onSurfaceVariantSummary, fontSize = 22.sp) })
}

@Composable
private fun Hint(text: String) {
    Text(text, color = MiuixTheme.colorScheme.onSurfaceVariantSummary, fontSize = 12.sp, lineHeight = 19.sp)
}

@Composable
private fun HardwarePage(state: HomeUiState, action: (String) -> Unit) {
    PageHeader("PERFORMANCE", "硬件", "为你的 Windows 分配合适的性能。")
    SectionTitle("计算资源")
    Panel {
        NumberSetting("虚拟机内存", state.memory, "MiB", state.memoryError, state.memoryHint, !state.busy) {
            state.memory = it; state.memoryError = null; action("save-settings")
        }
        NumberSetting("CPU 核心", state.cores, "核", state.coresError,
            stringResource(R.string.cores_description), !state.busy) {
            state.cores = it; state.coresError = null; action("save-settings")
        }
        NumberSetting("JIT 缓存", state.jit, "MiB", state.jitError,
            stringResource(R.string.jit_description), !state.busy) {
            state.jit = it; state.jitError = null; action("save-settings")
        }
        Hint(stringResource(R.string.memory_description))
    }
    SectionTitle("图形与调度")
    Panel {
        ActionRow("GPU 协议", state.gpuLabel, !state.busy) { action("gpu") }
        Hint("需在 Windows 中安装匹配的 GPU 驱动。更改在下次启动时生效。")
        ActionRow("客体首选刷新率", "${state.refreshHz} Hz · 下次冷启动生效", !state.busy) { action("refresh-rate") }
        ActionRow("JIT CPU 选核", state.affinityLabel, !state.busy) { action("affinity") }
    }
    SectionTitle("实验性硬件")
    Panel {
        ActionRow(if (state.checkingGunyah) "正在检查 Root 与内核…" else "Gunyah · Root 与内核检查",
            enabled = !state.busy && !state.checkingGunyah) { action("gunyah-check") }
        if (state.checkingGunyah) CircularProgressIndicator(Modifier.size(24.dp), strokeWidth = 2.dp)
        ActionRow("Gunyah 独立运行模式", enabled = !state.busy) { action("gunyah") }
    }
}

@Composable
private fun NumberSetting(label: String, value: String, suffix: String, error: String?, hint: String,
    enabled: Boolean, onChange: (String) -> Unit) {
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        TextField(value = value, onValueChange = onChange, modifier = Modifier.fillMaxWidth(),
            enabled = enabled, label = "$label · $suffix", singleLine = true,
            borderColor = if (error != null) MiuixTheme.colorScheme.error else MiuixTheme.colorScheme.primary,
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number), cornerRadius = 14.dp)
        Text(error ?: hint, color = if (error != null) MiuixTheme.colorScheme.error else
            MiuixTheme.colorScheme.onSurfaceVariantSummary, fontSize = 12.sp, lineHeight = 18.sp)
    }
}

@Composable
private fun SettingsPage(state: HomeUiState, action: (String) -> Unit) {
    PageHeader("PREFERENCES", "设置", "连接体验、引导文件和本地存储。")
    SectionTitle("桌面与悬浮窗")
    Panel {
        ActionRow("悬浮窗权限", if (state.overlayGranted) "已授权" else "未授权 · 前往设置", !state.busy) { action("overlay") }
        ActionRow("Windows 程序悬浮窗", "将 Windows 程序显示在安卓桌面", !state.busy) { action("fusion") }
    }
    SectionTitle("引导与安装介质")
    Panel {
        ActionRow(stringResource(R.string.import_iso), enabled = !state.busy) { action("import-iso") }
        ActionRow(stringResource(R.string.import_firmware), enabled = !state.busy) { action("import-firmware") }
        ActionRow(stringResource(R.string.import_nvram), enabled = !state.busy) { action("import-nvram") }
        ActionRow(stringResource(R.string.remove_iso), enabled = !state.busy) { action("remove-iso") }
        HorizontalDivider(color = MiuixTheme.colorScheme.onSurface.copy(alpha = 0.08f))
        ActionRow(stringResource(R.string.start_uefi), enabled = !state.busy) { action("uefi") }
        Hint(stringResource(R.string.uefi_description))
    }
    SectionTitle(stringResource(R.string.storage_title))
    Panel { SelectionContainer { Hint(state.status) } }
    Text("Windows ARM64 · 实验性版本", Modifier.fillMaxWidth().padding(top = 12.dp),
        color = MiuixTheme.colorScheme.onSurfaceVariantSummary, fontSize = 12.sp)
}

@Preview(name = "虚拟机 · 浅色", showBackground = true)
@Composable
private fun HomePreview() {
    HomeTheme(false) { HomeScreen(HomeUiState().apply { hasDisk = true; diskSize = "64 GB" }) {} }
}

@Preview(name = "硬件 · 深色", showBackground = true)
@Composable
private fun HardwarePreview() {
    HomeTheme(true) { HomeScreen(HomeUiState().apply { page = 1; gpuLabel = "UTM / Neptune" }) {} }
}
