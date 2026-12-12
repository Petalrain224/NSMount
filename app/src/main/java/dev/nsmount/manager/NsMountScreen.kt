// SPDX-License-Identifier: Apache-2.0
package dev.nsmount.manager

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.launch

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun NsMountScreen(repository: NsMountRepository) {
    val scope = rememberCoroutineScope()
    var status by remember { mutableStateOf<RuntimeStatus?>(null) }
    var spaces by remember { mutableStateOf<List<String>>(emptyList()) }
    var selectedSpace by remember { mutableStateOf<String?>(null) }
    var mountsText by remember { mutableStateOf("") }
    var installedApps by remember { mutableStateOf<List<InstalledApp>>(emptyList()) }
    var mappings by remember { mutableStateOf<List<AppMapping>>(emptyList()) }
    var newSpaceId by remember { mutableStateOf("") }
    var newMappingPackage by remember { mutableStateOf("") }
    var newMappingSpace by remember { mutableStateOf("") }
    var appMenuExpanded by remember { mutableStateOf(false) }
    var spaceMenuExpanded by remember { mutableStateOf(false) }
    var busy by remember { mutableStateOf(false) }
    var message by remember { mutableStateOf("") }
    var error by remember { mutableStateOf("") }
    var logText by remember { mutableStateOf<String?>(null) }
    var spacePendingDelete by remember { mutableStateOf<String?>(null) }

    suspend fun reloadEverything() {
        val currentStatus = repository.status()
        status = currentStatus
        if (!currentStatus.rootAvailable) {
            spaces = emptyList()
            mappings = emptyList()
            installedApps = emptyList()
            selectedSpace = null
            return
        }
        val loadedSpaces = repository.listSpaces()
        spaces = loadedSpaces
        mappings = repository.readApps()
        installedApps = repository.installedApps()
        if (selectedSpace !in loadedSpaces) {
            selectedSpace = loadedSpaces.firstOrNull()
        }
        if (newMappingSpace !in loadedSpaces) {
            newMappingSpace = selectedSpace.orEmpty()
        }
    }

    fun refresh() {
        scope.launch {
            busy = true
            error = ""
            try {
                reloadEverything()
            } catch (failure: Exception) {
                error = failure.message ?: failure.javaClass.simpleName
            } finally {
                busy = false
            }
        }
    }

    fun deleteSpace(space: String) {
        scope.launch {
            busy = true
            error = ""
            try {
                repository.deleteSpace(space)
                val remainingMappings = mappings.filterNot { it.spaceId == space }
                if (remainingMappings.size != mappings.size) {
                    repository.writeApps(remainingMappings)
                }
                if (selectedSpace == space) selectedSpace = null
                if (newMappingSpace == space) newMappingSpace = ""
                message = "已删除 space：$space"
                reloadEverything()
            } catch (failure: Exception) {
                error = failure.message ?: failure.javaClass.simpleName
            } finally {
                busy = false
            }
        }
    }

    LaunchedEffect(Unit) { refresh() }

    LaunchedEffect(selectedSpace) {
        val space = selectedSpace ?: run {
            mountsText = ""
            return@LaunchedEffect
        }
        try {
            mountsText = repository.readMountsConf(space)
        } catch (failure: Exception) {
            mountsText = ""
            error = failure.message ?: failure.javaClass.simpleName
        }
    }

    spacePendingDelete?.let { space ->
        AlertDialog(
            onDismissRequest = { spacePendingDelete = null },
            title = { Text("删除 space？") },
            text = {
                Text(
                    "将删除 space“$space”、其 mounts.conf，并移除指向它的应用映射。" +
                        "正在使用该空间的已启动应用需要强制停止，daemon 会在下次请求时按新配置重建 holder。"
                )
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        spacePendingDelete = null
                        deleteSpace(space)
                    },
                    colors = ButtonDefaults.textButtonColors(
                        contentColor = MaterialTheme.colorScheme.error,
                    ),
                ) { Text("删除") }
            },
            dismissButton = {
                TextButton(onClick = { spacePendingDelete = null }) { Text("取消") }
            },
        )
    }

    Scaffold(
        topBar = {
            TopAppBar(
                title = {
                    Column {
                        Text("NSMount", fontWeight = FontWeight.SemiBold)
                        Text(
                            "命名空间挂载管理器",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                },
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                ),
            )
        },
    ) { padding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 16.dp, vertical = 12.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            if (busy) {
                LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
            }

            ErrorBanner(error) { error = "" }
            MessageBanner(message) { message = "" }

            StatusCard(
                status = status,
                busy = busy,
                onRefresh = { refresh() },
                onStart = {
                    scope.launch {
                        busy = true
                        error = ""
                        try {
                            repository.startDaemon()
                            message = "daemon 启动命令已执行"
                            reloadEverything()
                        } catch (failure: Exception) {
                            error = failure.message ?: failure.javaClass.simpleName
                        } finally {
                            busy = false
                        }
                    }
                },
                onStop = {
                    scope.launch {
                        busy = true
                        error = ""
                        try {
                            repository.stopDaemon()
                            message = "daemon 已停止，所有 holder 命名空间已释放"
                            reloadEverything()
                        } catch (failure: Exception) {
                            error = failure.message ?: failure.javaClass.simpleName
                        } finally {
                            busy = false
                        }
                    }
                },
                onLoadLog = {
                    scope.launch {
                        try {
                            logText = repository.readDaemonLog()
                        } catch (failure: Exception) {
                            error = failure.message ?: failure.javaClass.simpleName
                        }
                    }
                },
            )

            logText?.let { log ->
                SectionCard("daemon.log") {
                    Text(
                        text = log.ifBlank { "日志为空" },
                        style = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
                        modifier = Modifier.fillMaxWidth(),
                    )
                    TextButton(onClick = { logText = null }) { Text("关闭日志") }
                }
            }

            SectionCard("挂载空间") {
                Text(
                    "每个 space 拥有独立的挂载视图。应用只有出现在下方映射中才会进入对应命名空间。",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    OutlinedTextField(
                        value = newSpaceId,
                        onValueChange = { newSpaceId = it.trim() },
                        label = { Text("space-id") },
                        singleLine = true,
                        modifier = Modifier.weight(1f),
                    )
                    Button(
                        onClick = {
                            scope.launch {
                                busy = true
                                error = ""
                                try {
                                    repository.createSpace(newSpaceId)
                                    message = "已创建 space：$newSpaceId"
                                    selectedSpace = newSpaceId
                                    newSpaceId = ""
                                    reloadEverything()
                                } catch (failure: Exception) {
                                    error = failure.message ?: failure.javaClass.simpleName
                                } finally {
                                    busy = false
                                }
                            }
                        },
                        enabled = newSpaceId.isNotBlank() && !busy,
                    ) { Text("创建") }
                }

                if (spaces.isEmpty()) {
                    EmptyHint("还没有 space。输入 space-id 创建第一个挂载命名空间。")
                } else {
                    spaces.forEach { space ->
                        val selected = selectedSpace == space
                        Card(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable { selectedSpace = space },
                            colors = CardDefaults.cardColors(
                                containerColor = if (selected) {
                                    MaterialTheme.colorScheme.secondaryContainer
                                } else {
                                    MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.35f)
                                },
                            ),
                        ) {
                            Row(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .padding(start = 14.dp, top = 8.dp, end = 8.dp, bottom = 8.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Box(
                                    modifier = Modifier
                                        .size(8.dp)
                                        .clip(CircleShape)
                                        .background(
                                            if (selected) MaterialTheme.colorScheme.primary
                                            else MaterialTheme.colorScheme.outline
                                        ),
                                )
                                Column(
                                    modifier = Modifier
                                        .weight(1f)
                                        .padding(horizontal = 10.dp),
                                ) {
                                    Text(space, style = MaterialTheme.typography.titleSmall)
                                    Text(
                                        if (selected) "正在编辑挂载配置" else "点击编辑挂载配置",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    )
                                }
                                TextButton(onClick = { selectedSpace = space }) {
                                    Text(if (selected) "已选择" else "编辑")
                                }
                                TextButton(
                                    onClick = { spacePendingDelete = space },
                                    colors = ButtonDefaults.textButtonColors(
                                        contentColor = MaterialTheme.colorScheme.error,
                                    ),
                                ) { Text("删除") }
                            }
                        }
                    }
                }
            }

            selectedSpace?.let { space ->
                SectionCard("挂载配置 · $space") {
                    Text(
                        "每行一条：bind <source> <target> [options] 或 tmpfs <target> <size> [options]。路径不能含空格。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    OutlinedTextField(
                        value = mountsText,
                        onValueChange = { mountsText = it },
                        label = { Text("mounts.conf") },
                        minLines = 7,
                        maxLines = 14,
                        textStyle = MaterialTheme.typography.bodySmall.copy(
                            fontFamily = FontFamily.Monospace,
                        ),
                        modifier = Modifier.fillMaxWidth(),
                    )
                    Text(
                        "access=app 会递归修改挂载树的所有者、权限和 SELinux 标签，仅在你明确需要时使用。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                    Button(
                        onClick = {
                            scope.launch {
                                busy = true
                                error = ""
                                try {
                                    repository.writeMountsConf(space, mountsText)
                                    message = "已保存 $space/mounts.conf；已启动的应用需强制停止后才会进入新配置。"
                                    reloadEverything()
                                } catch (failure: Exception) {
                                    error = failure.message ?: failure.javaClass.simpleName
                                } finally {
                                    busy = false
                                }
                            }
                        },
                        enabled = !busy,
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text("保存挂载配置") }
                }
            }

            SectionCard("应用映射") {
                Text(
                    "映射由 root daemon 最终判定；未映射应用不会获得 namespace FD，也不会创建任何 NSMount 挂载。修改映射后请强制停止目标应用再重新启动。",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                Text("选择应用", style = MaterialTheme.typography.labelMedium)
                Box(modifier = Modifier.fillMaxWidth()) {
                    OutlinedButton(
                        onClick = { appMenuExpanded = true },
                        modifier = Modifier.fillMaxWidth(),
                        enabled = installedApps.isNotEmpty() && !busy,
                    ) {
                        Text(
                            text = installedApps.firstOrNull { it.packageName == newMappingPackage }
                                ?.let { "${it.label} · ${it.packageName}" }
                                ?: "选择已安装应用",
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    DropdownMenu(
                        expanded = appMenuExpanded,
                        onDismissRequest = { appMenuExpanded = false },
                    ) {
                        installedApps.forEach { app ->
                            DropdownMenuItem(
                                text = {
                                    Text(
                                        if (app.label == app.packageName) app.packageName
                                        else "${app.label} · ${app.packageName}",
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                },
                                onClick = {
                                    newMappingPackage = app.packageName
                                    appMenuExpanded = false
                                },
                            )
                        }
                    }
                }

                Text("目标 space", style = MaterialTheme.typography.labelMedium)
                Box(modifier = Modifier.fillMaxWidth()) {
                    OutlinedButton(
                        onClick = { spaceMenuExpanded = true },
                        modifier = Modifier.fillMaxWidth(),
                        enabled = spaces.isNotEmpty() && !busy,
                    ) {
                        Text(newMappingSpace.ifBlank { "选择 space" })
                    }
                    DropdownMenu(
                        expanded = spaceMenuExpanded,
                        onDismissRequest = { spaceMenuExpanded = false },
                    ) {
                        spaces.forEach { space ->
                            DropdownMenuItem(
                                text = { Text(space) },
                                onClick = {
                                    newMappingSpace = space
                                    spaceMenuExpanded = false
                                },
                            )
                        }
                    }
                }

                Button(
                    onClick = {
                        scope.launch {
                            busy = true
                            error = ""
                            try {
                                require(newMappingPackage.isNotBlank()) { "请选择应用" }
                                require(newMappingSpace.isNotBlank()) { "请选择 space" }
                                val updated = mappings
                                    .filterNot { it.packageName == newMappingPackage } +
                                    AppMapping(newMappingPackage, newMappingSpace)
                                repository.writeApps(updated)
                                mappings = repository.readApps()
                                message = "已映射 $newMappingPackage → $newMappingSpace；请强制停止该应用后重新启动。"
                            } catch (failure: Exception) {
                                error = failure.message ?: failure.javaClass.simpleName
                            } finally {
                                busy = false
                            }
                        }
                    },
                    enabled = !busy && newMappingPackage.isNotBlank() &&
                        newMappingSpace.isNotBlank() && spaces.isNotEmpty(),
                    modifier = Modifier.fillMaxWidth(),
                ) { Text("保存应用映射") }

                if (mappings.isEmpty()) {
                    EmptyHint("apps.conf 当前为空。")
                } else {
                    HorizontalDivider()
                    mappings.forEach { mapping ->
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    mapping.packageName,
                                    style = MaterialTheme.typography.bodyMedium,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                Text(
                                    "→ ${mapping.spaceId}",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = if (mapping.spaceId in spaces) {
                                        MaterialTheme.colorScheme.onSurfaceVariant
                                    } else {
                                        MaterialTheme.colorScheme.error
                                    },
                                )
                            }
                            TextButton(
                                onClick = {
                                    scope.launch {
                                        busy = true
                                        error = ""
                                        try {
                                            repository.writeApps(
                                                mappings.filterNot {
                                                    it.packageName == mapping.packageName
                                                }
                                            )
                                            mappings = repository.readApps()
                                            message = "已删除映射：${mapping.packageName}"
                                        } catch (failure: Exception) {
                                            error = failure.message ?: failure.javaClass.simpleName
                                        } finally {
                                            busy = false
                                        }
                                    }
                                },
                                enabled = !busy,
                                colors = ButtonDefaults.textButtonColors(
                                    contentColor = MaterialTheme.colorScheme.error,
                                ),
                            ) { Text("删除") }
                        }
                    }
                }
            }

            Text(
                "所有配置写入都需要 root。已有进程不会自动迁移，修改后必须强制停止目标应用并重新启动。",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun StatusCard(
    status: RuntimeStatus?,
    busy: Boolean,
    onRefresh: () -> Unit,
    onStart: () -> Unit,
    onStop: () -> Unit,
    onLoadLog: () -> Unit,
) {
    SectionCard("运行状态") {
        if (status == null) {
            Row(
                horizontalArrangement = Arrangement.spacedBy(10.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                CircularProgressIndicator(modifier = Modifier.size(18.dp))
                Text("正在读取运行状态…")
            }
        } else {
            StatusRow("Root 权限", status.rootAvailable)
            StatusRow("模块已安装", status.moduleInstalled)
            StatusRow("daemon 运行中", status.daemonRunning)
            if (status.daemonPid.isNotBlank()) {
                Text(
                    "PID: ${status.daemonPid}",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            HorizontalDivider()
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedButton(
                    onClick = onRefresh,
                    enabled = !busy,
                    modifier = Modifier.weight(1f),
                ) { Text("刷新") }
                Button(
                    onClick = onStart,
                    enabled = status.rootAvailable && !busy && !status.daemonRunning,
                    modifier = Modifier.weight(1f),
                ) { Text("启动 daemon") }
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedButton(
                    onClick = onStop,
                    enabled = status.rootAvailable && !busy && status.daemonRunning,
                    modifier = Modifier.weight(1f),
                ) { Text("停止 daemon") }
                OutlinedButton(
                    onClick = onLoadLog,
                    enabled = status.rootAvailable && !busy,
                    modifier = Modifier.weight(1f),
                ) { Text("查看日志") }
            }
        }
    }
}

@Composable
private fun StatusRow(label: String, value: Boolean) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        Box(
            modifier = Modifier
                .size(8.dp)
                .clip(CircleShape)
                .background(if (value) Color(0xFF2E7D32) else MaterialTheme.colorScheme.error),
        )
        Text(label, modifier = Modifier.weight(1f))
        Text(
            if (value) "正常" else "不可用",
            style = MaterialTheme.typography.labelMedium,
            color = if (value) Color(0xFF2E7D32) else MaterialTheme.colorScheme.error,
        )
    }
}

@Composable
private fun SectionCard(title: String, content: @Composable () -> Unit) {
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Text(
                title,
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            content()
        }
    }
}

@Composable
private fun EmptyHint(text: String) {
    Text(
        text,
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 4.dp),
    )
}

@Composable
private fun ErrorBanner(text: String, onDismiss: () -> Unit) {
    if (text.isBlank()) return
    Card(
        modifier = Modifier.fillMaxWidth(),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.errorContainer,
        ),
    ) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                "操作失败",
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onErrorContainer,
            )
            Text(
                text,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onErrorContainer,
            )
            TextButton(onClick = onDismiss) { Text("关闭") }
        }
    }
}

@Composable
private fun MessageBanner(text: String, onDismiss: () -> Unit) {
    if (text.isBlank()) return
    Card(
        modifier = Modifier.fillMaxWidth(),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.secondaryContainer,
        ),
    ) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                "提示",
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
            )
            Text(
                text,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
            )
            TextButton(onClick = onDismiss) { Text("关闭") }
        }
    }
}
