// SPDX-License-Identifier: Apache-2.0
package dev.nsmount.manager

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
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
import androidx.compose.material3.IconButton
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
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import kotlinx.coroutines.launch

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun NsMountScreen(
    repository: NsMountRepository,
    selectedLanguage: AppLanguage,
    onLanguageSelected: (AppLanguage) -> Unit,
) {
    val context = LocalContext.current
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
    val logScrollState = rememberScrollState()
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
                message = context.getString(R.string.message_space_deleted, space)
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
            title = { Text(stringResource(R.string.delete_space_title)) },
            text = {
                Text(stringResource(R.string.delete_space_message, space))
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
                ) { Text(stringResource(R.string.action_delete)) }
            },
            dismissButton = {
                TextButton(onClick = { spacePendingDelete = null }) { Text(stringResource(R.string.action_cancel)) }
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
                            stringResource(R.string.app_subtitle),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                },
                actions = {
                    LanguageMenu(
                        selected = selectedLanguage,
                        onSelect = onLanguageSelected,
                    )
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
                            message = context.getString(R.string.message_daemon_start_command_sent)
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
                            message = context.getString(R.string.message_daemon_stopped)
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
                    val emptyLogText = stringResource(R.string.log_empty)
                    Text(
                        text = log.ifBlank { emptyLogText },
                        style = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 280.dp)
                            .verticalScroll(logScrollState),
                    )
                    TextButton(onClick = { logText = null }) { Text(stringResource(R.string.action_close_log)) }
                }
            }

            SectionCard(stringResource(R.string.section_spaces)) {
                Text(
                    stringResource(R.string.spaces_help),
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
                        label = { Text(stringResource(R.string.space_id_label)) },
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
                                    message = context.getString(R.string.message_space_created, newSpaceId)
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
                    ) { Text(stringResource(R.string.action_create)) }
                }

                if (spaces.isEmpty()) {
                    EmptyHint(stringResource(R.string.no_spaces_hint))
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
                                        if (selected) stringResource(R.string.space_editing) else stringResource(R.string.space_tap_to_edit),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    )
                                }
                                TextButton(onClick = { selectedSpace = space }) {
                                    Text(if (selected) stringResource(R.string.action_selected) else stringResource(R.string.action_edit))
                                }
                                TextButton(
                                    onClick = { spacePendingDelete = space },
                                    colors = ButtonDefaults.textButtonColors(
                                        contentColor = MaterialTheme.colorScheme.error,
                                    ),
                                ) { Text(stringResource(R.string.action_delete)) }
                            }
                        }
                    }
                }
            }

            selectedSpace?.let { space ->
                SectionCard(stringResource(R.string.section_mount_config, space)) {
                    Text(
                        stringResource(R.string.mount_config_help),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    OutlinedTextField(
                        value = mountsText,
                        onValueChange = { mountsText = it },
                        label = { Text(stringResource(R.string.mounts_conf_label)) },
                        minLines = 7,
                        maxLines = 14,
                        textStyle = MaterialTheme.typography.bodySmall.copy(
                            fontFamily = FontFamily.Monospace,
                        ),
                        modifier = Modifier.fillMaxWidth(),
                    )
                    Text(
                        stringResource(R.string.access_app_warning),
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
                                    message = context.getString(R.string.message_mounts_saved, space)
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
                    ) { Text(stringResource(R.string.action_save_mount_config)) }
                }
            }

            SectionCard(stringResource(R.string.section_app_mappings)) {
                Text(
                    stringResource(R.string.app_mappings_help),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                Text(stringResource(R.string.select_app_label), style = MaterialTheme.typography.labelMedium)
                val selectedApp = installedApps.firstOrNull {
                    it.packageName == newMappingPackage
                }
                val selectedAppText = if (selectedApp != null) {
                    appDisplayName(selectedApp)
                } else {
                    stringResource(R.string.select_installed_app)
                }
                OutlinedButton(
                    onClick = { appMenuExpanded = true },
                    modifier = Modifier.fillMaxWidth(),
                    enabled = installedApps.isNotEmpty() && !busy,
                ) {
                    Text(
                        text = selectedAppText,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                if (appMenuExpanded) {
                    AppSelectionDialog(
                        apps = installedApps,
                        selectedPackage = newMappingPackage,
                        onSelect = { app ->
                            newMappingPackage = app.packageName
                            appMenuExpanded = false
                        },
                        onDismiss = { appMenuExpanded = false },
                    )
                }

                Text(stringResource(R.string.target_space_label), style = MaterialTheme.typography.labelMedium)
                Box(modifier = Modifier.fillMaxWidth()) {
                    OutlinedButton(
                        onClick = { spaceMenuExpanded = true },
                        modifier = Modifier.fillMaxWidth(),
                        enabled = spaces.isNotEmpty() && !busy,
                    ) {
                        val spaceSelectionText = if (newMappingSpace.isBlank()) {
                            stringResource(R.string.select_space)
                        } else {
                            newMappingSpace
                        }
                        Text(spaceSelectionText)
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
                                require(newMappingPackage.isNotBlank()) { context.getString(R.string.error_select_app) }
                                require(newMappingSpace.isNotBlank()) { context.getString(R.string.error_select_space) }
                                val updated = mappings
                                    .filterNot { it.packageName == newMappingPackage } +
                                    AppMapping(newMappingPackage, newMappingSpace)
                                repository.writeApps(updated)
                                mappings = repository.readApps()
                                message = context.getString(R.string.message_mapping_saved, newMappingPackage, newMappingSpace)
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
                ) { Text(stringResource(R.string.action_save_app_mapping)) }

                if (mappings.isEmpty()) {
                    EmptyHint(stringResource(R.string.no_mappings_hint))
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
                                    stringResource(R.string.mapping_to_space, mapping.spaceId),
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
                                            message = context.getString(R.string.message_mapping_deleted, mapping.packageName)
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
                            ) { Text(stringResource(R.string.action_delete)) }
                        }
                    }
                }
            }

            Text(
                stringResource(R.string.footer_note),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun LanguageMenu(
    selected: AppLanguage,
    onSelect: (AppLanguage) -> Unit,
) {
    var expanded by remember { mutableStateOf(false) }
    Box {
        IconButton(
            onClick = { expanded = true },
            modifier = Modifier.size(40.dp),
        ) {
            GlobeIcon(modifier = Modifier.size(18.dp))
        }
        DropdownMenu(
            expanded = expanded,
            onDismissRequest = { expanded = false },
        ) {
            AppLanguage.entries.forEach { language ->
                DropdownMenuItem(
                    text = { Text(stringResource(language.labelRes)) },
                    onClick = {
                        expanded = false
                        if (language != selected) onSelect(language)
                    },
                )
            }
        }
    }
}

@Composable
private fun GlobeIcon(modifier: Modifier = Modifier) {
    val color = MaterialTheme.colorScheme.onSurface
    Canvas(modifier = modifier) {
        val strokeWidth = 1.4.dp.toPx()
        val radius = size.minDimension / 2f - strokeWidth / 2f
        val center = Offset(size.width / 2f, size.height / 2f)
        drawCircle(
            color = color,
            radius = radius,
            center = center,
            style = Stroke(width = strokeWidth),
        )
        drawLine(
            color = color,
            start = Offset(center.x, center.y - radius),
            end = Offset(center.x, center.y + radius),
            strokeWidth = strokeWidth,
        )
        drawLine(
            color = color,
            start = Offset(center.x - radius, center.y),
            end = Offset(center.x + radius, center.y),
            strokeWidth = strokeWidth,
        )
        drawOval(
            color = color,
            topLeft = Offset(center.x - radius * 0.45f, center.y - radius),
            size = Size(radius * 0.9f, radius * 2f),
            style = Stroke(width = strokeWidth),
        )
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
    SectionCard(stringResource(R.string.section_runtime_status)) {
        if (status == null) {
            Row(
                horizontalArrangement = Arrangement.spacedBy(10.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                CircularProgressIndicator(modifier = Modifier.size(18.dp))
                Text(stringResource(R.string.status_loading))
            }
        } else {
            StatusRow(stringResource(R.string.status_root), status.rootAvailable)
            StatusRow(stringResource(R.string.status_module_installed), status.moduleInstalled)
            StatusRow(stringResource(R.string.status_daemon_running), status.daemonRunning)
            if (status.daemonPid.isNotBlank()) {
                Text(
                    stringResource(R.string.status_daemon_pid, status.daemonPid),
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
                ) { Text(stringResource(R.string.action_refresh)) }
                Button(
                    onClick = onStart,
                    enabled = status.rootAvailable && !busy && !status.daemonRunning,
                    modifier = Modifier.weight(1f),
                ) { Text(stringResource(R.string.action_start_daemon)) }
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedButton(
                    onClick = onStop,
                    enabled = status.rootAvailable && !busy && status.daemonRunning,
                    modifier = Modifier.weight(1f),
                ) { Text(stringResource(R.string.action_stop_daemon)) }
                OutlinedButton(
                    onClick = onLoadLog,
                    enabled = status.rootAvailable && !busy,
                    modifier = Modifier.weight(1f),
                ) { Text(stringResource(R.string.action_view_log)) }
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
            if (value) stringResource(R.string.status_ok) else stringResource(R.string.status_unavailable),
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
                stringResource(R.string.banner_error_title),
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onErrorContainer,
            )
            Text(
                text,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onErrorContainer,
            )
            TextButton(onClick = onDismiss) { Text(stringResource(R.string.action_close)) }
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
                stringResource(R.string.banner_message_title),
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
            )
            Text(
                text,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
            )
            TextButton(onClick = onDismiss) { Text(stringResource(R.string.action_close)) }
        }
    }
}


private fun appDisplayName(app: InstalledApp): String {
    return if (app.label == app.packageName) {
        app.packageName
    } else {
        "${app.label} · ${app.packageName}"
    }
}

@Composable
private fun AppSelectionDialog(
    apps: List<InstalledApp>,
    selectedPackage: String,
    onSelect: (InstalledApp) -> Unit,
    onDismiss: () -> Unit,
) {
    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .padding(horizontal = 24.dp, vertical = 40.dp),
            contentAlignment = Alignment.Center,
        ) {
            Card(
                modifier = Modifier
                    .widthIn(max = 480.dp)
                    .fillMaxWidth()
                    .heightIn(max = 520.dp),
                shape = MaterialTheme.shapes.extraLarge,
                colors = CardDefaults.cardColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                ),
                elevation = CardDefaults.cardElevation(defaultElevation = 8.dp),
            ) {
                Column {
                    Text(
                        text = stringResource(R.string.select_app_title),
                        style = MaterialTheme.typography.titleLarge,
                        fontWeight = FontWeight.SemiBold,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 20.dp, vertical = 16.dp),
                    )
                    HorizontalDivider()
                    LazyColumn(
                        modifier = Modifier
                            .fillMaxWidth()
                            .weight(1f, fill = false),
                    ) {
                        items(apps, key = { it.packageName }) { app ->
                            val selected = app.packageName == selectedPackage
                            Row(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .background(
                                        if (selected) {
                                            MaterialTheme.colorScheme.secondaryContainer
                                        } else {
                                            Color.Transparent
                                        }
                                    )
                                    .clickable { onSelect(app) }
                                    .padding(horizontal = 20.dp, vertical = 14.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Text(
                                    text = appDisplayName(app),
                                    style = MaterialTheme.typography.bodyLarge,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                    modifier = Modifier.weight(1f),
                                )
                                if (selected) {
                                    Text(
                                        text = "✓",
                                        color = MaterialTheme.colorScheme.primary,
                                        fontWeight = FontWeight.Bold,
                                    )
                                }
                            }
                        }
                    }
                    HorizontalDivider()
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 8.dp, vertical = 4.dp),
                        horizontalArrangement = Arrangement.End,
                    ) {
                        TextButton(onClick = onDismiss) {
                            Text(stringResource(R.string.action_cancel))
                        }
                    }
                }
            }
        }
    }
}
