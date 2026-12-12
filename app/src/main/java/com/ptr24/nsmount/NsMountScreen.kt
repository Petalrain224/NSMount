// SPDX-License-Identifier: Apache-2.0
package com.ptr24.nsmount

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.weight
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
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

    Scaffold(
        topBar = { TopAppBar(title = { Text("NSMount Manager") }) },
    ) { padding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .verticalScroll(rememberScrollState())
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            if (busy) {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    CircularProgressIndicator(modifier = Modifier.weight(0.08f))
                    Text("正在读取配置…", modifier = Modifier.weight(0.92f))
                }
            }
            if (error.isNotBlank()) {
                MessageCard("错误", error, isError = true) {
                    error = ""
                }
            }
            if (message.isNotBlank()) {
                MessageCard("提示", message, isError = false) {
                    message = ""
                }
            }

            StatusCard(
                status = status,
                onRefresh = { refresh() },
                onStart = {
                    scope.launch {
                        busy = true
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
                        try {
                            repository.stopDaemon()
                            message = "daemon 已停止"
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
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    TextButton(onClick = { logText = null }) { Text("关闭日志") }
                }
            }

            SectionCard("命名空间") {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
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
                    Text("还没有 space。space-id 仅允许字母、数字、点、下划线和短横线。")
                } else {
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        spaces.forEach { space ->
                            FilterChip(
                                selected = selectedSpace == space,
                                onClick = { selectedSpace = space },
                                label = { Text(space) },
                            )
                        }
                    }
                }
            }

            selectedSpace?.let { space ->
                SectionCard("挂载配置 · $space") {
                    Text(
                        "每行一条：bind <source> <target> [options]，或 tmpfs <target> <size> [options]。路径不能含空格。",
                        style = MaterialTheme.typography.bodySmall,
                    )
                    OutlinedTextField(
                        value = mountsText,
                        onValueChange = { mountsText = it },
                        label = { Text("mounts.conf") },
                        minLines = 7,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    Text(
                        "access=app 会递归修改挂载树的所有者/权限/SELinux 标签，仅在你明确需要时使用；同一 space 的多个应用共享第一个映射应用的访问 profile。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                    Button(
                        onClick = {
                            scope.launch {
                                busy = true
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
                    ) { Text("保存 mount 配置") }
                }
            }

            SectionCard("应用映射") {
                Text(
                    "apps.conf 决定哪些应用在 preAppSpecialize 阶段进入对应 space。未映射应用不会连接 daemon，也不会创建任何挂载。",
                    style = MaterialTheme.typography.bodySmall,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Box(modifier = Modifier.weight(1f)) {
                        OutlinedButton(
                            onClick = { appMenuExpanded = true },
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = newMappingPackage.ifBlank { "选择应用" },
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
                                            else "${app.label} (${app.packageName})",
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
                    Box(modifier = Modifier.weight(1f)) {
                        OutlinedButton(
                            onClick = { spaceMenuExpanded = true },
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = newMappingSpace.ifBlank { "选择 space" },
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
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
                }
                Button(
                    onClick = {
                        scope.launch {
                            busy = true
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
                    enabled = !busy && installedApps.isNotEmpty() && spaces.isNotEmpty(),
                ) { Text("添加/更新映射") }

                if (mappings.isEmpty()) {
                    Text("apps.conf 当前为空。")
                } else {
                    HorizontalDivider()
                    mappings.forEach { mapping ->
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(mapping.packageName, maxLines = 1, overflow = TextOverflow.Ellipsis)
                                Text(
                                    "space: ${mapping.spaceId}",
                                    style = MaterialTheme.typography.bodySmall,
                                )
                            }
                            TextButton(
                                onClick = {
                                    scope.launch {
                                        busy = true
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
                            ) { Text("删除") }
                        }
                    }
                }
            }

            Text(
                "配置写入都需要 root。保存修改后，已运行的目标应用必须强制停止并重新启动；已有进程继续留在旧 namespace。",
                style = MaterialTheme.typography.bodySmall,
            )
        }
    }
}

@Composable
private fun StatusCard(
    status: RuntimeStatus?,
    onRefresh: () -> Unit,
    onStart: () -> Unit,
    onStop: () -> Unit,
    onLoadLog: () -> Unit,
) {
    SectionCard("运行状态") {
        if (status == null) {
            Text("读取中…")
        } else {
            StatusRow("Root", status.rootAvailable)
            StatusRow("模块已安装", status.moduleInstalled)
            StatusRow("daemon 运行中", status.daemonRunning)
            if (status.daemonPid.isNotBlank()) Text("PID: ${status.daemonPid}")
        }
        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedButton(onClick = onRefresh) { Text("刷新") }
            Button(onClick = onStart, enabled = status?.rootAvailable == true) { Text("启动 daemon") }
            OutlinedButton(onClick = onStop, enabled = status?.rootAvailable == true) { Text("停止 daemon") }
            TextButton(onClick = onLoadLog, enabled = status?.rootAvailable == true) { Text("日志") }
        }
    }
}

@Composable
private fun StatusRow(label: String, value: Boolean) {
    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        Text(label, modifier = Modifier.weight(1f))
        Text(if (value) "是" else "否")
    }
}

@Composable
private fun SectionCard(title: String, content: @Composable () -> Unit) {
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(title, style = MaterialTheme.typography.titleMedium)
            content()
        }
    }
}

@Composable
private fun MessageCard(
    title: String,
    body: String,
    isError: Boolean,
    onDismiss: () -> Unit,
) {
    Card(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                title,
                style = MaterialTheme.typography.titleSmall,
                color = if (isError) MaterialTheme.colorScheme.error
                else MaterialTheme.colorScheme.primary,
            )
            Text(body, style = MaterialTheme.typography.bodySmall)
            TextButton(onClick = onDismiss) { Text("关闭") }
        }
    }
}
