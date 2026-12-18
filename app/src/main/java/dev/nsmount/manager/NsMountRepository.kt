// SPDX-License-Identifier: Apache-2.0
package dev.nsmount.manager

import android.content.Context
import android.content.pm.PackageManager
import android.util.Base64
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

data class RuntimeStatus(
    val rootAvailable: Boolean,
    val moduleInstalled: Boolean,
    val daemonRunning: Boolean,
    val daemonPid: String,
)

data class InstalledApp(val packageName: String, val label: String)

data class AppMapping(val packageName: String, val spaceId: String)

class NsMountRepository(private val context: Context) {
    private val shell = RootShell()

    private val dataRoot = "/data/adb/nsmount"
    private val appsPath = "$dataRoot/apps.conf"
    private val spacesPath = "$dataRoot/spaces"
    private val moduleDir = "/data/adb/modules/nsmount"

    private val spaceIdRegex = Regex("^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")

    suspend fun status(): RuntimeStatus = withContext(Dispatchers.IO) {
        val rootResult = shell.run("id -u")
        val root = rootResult.ok && rootResult.output.trim() == "0"
        if (!root) {
            return@withContext RuntimeStatus(false, false, false, "")
        }
        val moduleResult = shell.run(
            "if [ -f ${shellQuote("$moduleDir/module.prop")} ]; then echo yes; else echo no; fi"
        )
        val pidResult = shell.run("pidof nsmount-daemon 2>/dev/null || true")
        val pid = pidResult.output.trim().lineSequence().firstOrNull().orEmpty()
        RuntimeStatus(
            rootAvailable = true,
            moduleInstalled = moduleResult.output.trim() == "yes",
            daemonRunning = pid.isNotEmpty(),
            daemonPid = pid,
        )
    }

    suspend fun installedApps(): List<InstalledApp> = withContext(Dispatchers.IO) {
        val pm = context.packageManager
        @Suppress("DEPRECATION")
        val installed = pm.getInstalledApplications(PackageManager.GET_META_DATA)
        installed.asSequence()
            .filter { it.packageName != context.packageName }
            .map {
                InstalledApp(
                    packageName = it.packageName,
                    label = runCatching { pm.getApplicationLabel(it).toString() }
                        .getOrDefault(it.packageName),
                )
            }
            .sortedWith(compareBy(String.CASE_INSENSITIVE_ORDER) { it.label })
            .toList()
    }

    suspend fun listSpaces(): List<String> = withContext(Dispatchers.IO) {
        val result = shell.run(
            """
            set -e
            if [ ! -d ${shellQuote(spacesPath)} ]; then
              exit 0
            fi
            for d in ${shellQuote(spacesPath)}/*; do
              [ -d "${'$'}d" ] || continue
              basename "${'$'}d"
            done
            exit 0
            """.trimIndent()
        )
        if (!result.ok) {
            val detail = result.output.trim().ifBlank {
                context.getString(R.string.error_exit_code, result.exitCode)
            }
            throw IllegalStateException(
                context.getString(R.string.error_cannot_list_spaces, detail)
            )
        }
        result.output.lineSequence()
            .map { it.trim() }
            .filter { spaceIdRegex.matches(it) }
            .sorted()
            .toList()
    }

    suspend fun createSpace(spaceId: String) = withContext(Dispatchers.IO) {
        requireValidSpaceId(spaceId)
        val dir = "$spacesPath/$spaceId"
        val conf = "$dir/mounts.conf"
        val result = shell.run(
            """
            set -e
            mkdir -p ${shellQuote(spacesPath)}
            chown 0:0 ${shellQuote(spacesPath)}
            chmod 700 ${shellQuote(spacesPath)}
            if [ -e ${shellQuote(dir)} ]; then
              echo "space already exists" >&2
              exit 3
            fi
            mkdir -m 700 ${shellQuote(dir)}
            chown 0:0 ${shellQuote(dir)}
            printf '%s\n' '# NSMount mounts: <bind|tmpfs> ...' > ${shellQuote(conf)}
            chown 0:0 ${shellQuote(conf)}
            chmod 600 ${shellQuote(conf)}
            """.trimIndent()
        )
        if (result.exitCode == 3) {
            throw IllegalStateException(context.getString(R.string.error_space_already_exists))
        }
        requireOk(result, context.getString(R.string.action_create_space))
    }

    suspend fun deleteSpace(spaceId: String) = withContext(Dispatchers.IO) {
        requireValidSpaceId(spaceId)
        val result = shell.run(
            """
            set -e
            [ ! -e ${shellQuote("$spacesPath/$spaceId")} ] || rm -rf ${shellQuote("$spacesPath/$spaceId")}
            """.trimIndent()
        )
        requireOk(result, context.getString(R.string.action_delete_space))
    }

    suspend fun readMountsConf(spaceId: String): String = withContext(Dispatchers.IO) {
        requireValidSpaceId(spaceId)
        val path = "$spacesPath/$spaceId/mounts.conf"
        val result = shell.run(
            """
            if [ -f ${shellQuote(path)} ]; then cat ${shellQuote(path)}; fi
            """.trimIndent()
        )
        requireOk(result, context.getString(R.string.action_read_mounts_conf))
        result.output
    }

    suspend fun writeMountsConf(spaceId: String, content: String) = withContext(Dispatchers.IO) {
        requireValidSpaceId(spaceId)
        mkdirs(spacesPath)
        writeFileAtomic("$spacesPath/$spaceId/mounts.conf", content)
    }

    suspend fun readApps(): List<AppMapping> = withContext(Dispatchers.IO) {
        val result = shell.run(
            """
            if [ -f ${shellQuote(appsPath)} ]; then cat ${shellQuote(appsPath)}; fi
            """.trimIndent()
        )
        requireOk(result, context.getString(R.string.action_read_apps_conf))
        parseApps(result.output)
    }

    suspend fun writeApps(mappings: List<AppMapping>) = withContext(Dispatchers.IO) {
        mkdirs(dataRoot)
        writeFileAtomic(appsPath, encodeApps(mappings))
    }

    suspend fun readDaemonLog(): String = withContext(Dispatchers.IO) {
        val logPath = "$dataRoot/daemon.log"
        val result = shell.run(
            """
            if [ -f ${shellQuote(logPath)} ]; then tail -c 65536 ${shellQuote(logPath)}; fi
            """.trimIndent()
        )
        requireOk(result, context.getString(R.string.action_read_daemon_log))
        result.output
    }

    suspend fun startDaemon() = withContext(Dispatchers.IO) {
        mkdirs(dataRoot)
        val daemon = "$moduleDir/bin/nsmount-daemon"
        val log = "$dataRoot/daemon.log"
        val result = shell.run(
            """
            set -e
            mkdir -p ${shellQuote(dataRoot)}
            chown 0:0 ${shellQuote(dataRoot)}
            chmod 700 ${shellQuote(dataRoot)}
            if pidof nsmount-daemon >/dev/null 2>&1; then exit 0; fi
            [ -x ${shellQuote(daemon)} ] || { echo "daemon binary not found" >&2; exit 4; }
            nohup ${shellQuote(daemon)} --data-root ${shellQuote(dataRoot)} --socket nsmount \
              --log-file ${shellQuote(log)} </dev/null >>${shellQuote(log)} 2>&1 &
            """.trimIndent()
        )
        if (result.exitCode == 4) {
            throw IllegalStateException(context.getString(R.string.error_daemon_binary_not_found))
        }
        requireOk(result, context.getString(R.string.action_start_daemon))
    }

    suspend fun stopDaemon() = withContext(Dispatchers.IO) {
        val result = shell.run(
            """
            for p in ${'$'}(pidof nsmount-daemon 2>/dev/null); do
              kill -TERM "${'$'}p" 2>/dev/null || true
            done
            exit 0
            """.trimIndent()
        )
        requireOk(result, context.getString(R.string.action_stop_daemon))
    }

    private fun mkdirs(path: String) {
        val result = shell.run(
            """
            set -e
            mkdir -p ${shellQuote(path)}
            chown 0:0 ${shellQuote(path)}
            chmod 700 ${shellQuote(path)}
            """.trimIndent()
        )
        requireOk(result, context.getString(R.string.action_prepare_directory))
    }

    private fun writeFileAtomic(path: String, content: String) {
        val parent = path.substringBeforeLast('/')
        val encoded = Base64.encodeToString(content.toByteArray(Charsets.UTF_8), Base64.NO_WRAP)
        val tempPrefix = shellQuote("$parent/.nsmount.tmp.")
        val result = shell.run(
            """
            set -e
            umask 077
            mkdir -p ${shellQuote(parent)}
            tmp=${tempPrefix}${'$'}${'$'}
            trap 'rm -f "${'$'}tmp"' EXIT
            printf '%s' '$encoded' | base64 -d > "${'$'}tmp"
            chown 0:0 "${'$'}tmp"
            chmod 600 "${'$'}tmp"
            mv -f "${'$'}tmp" ${shellQuote(path)}
            trap - EXIT
            """.trimIndent()
        )
        requireOk(result, context.getString(R.string.action_write_configuration))
    }

    private fun requireValidSpaceId(spaceId: String) {
        if (!spaceIdRegex.matches(spaceId)) {
            throw IllegalArgumentException(context.getString(R.string.error_invalid_space_id))
        }
    }

    private fun requireOk(result: RootResult, action: String) {
        if (!result.ok) {
            val detail = result.output.trim().ifBlank {
                context.getString(R.string.error_exit_code, result.exitCode)
            }
            throw IllegalStateException(
                context.getString(R.string.error_operation_failed, action, detail)
            )
        }
    }

    companion object {
        fun parseApps(text: String): List<AppMapping> {
            return text.lineSequence()
                .map { line -> line.substringBefore('#').trim() }
                .filter { it.isNotEmpty() }
                .mapNotNull { line ->
                    val fields = line.split(Regex("\\s+"))
                    if (fields.size == 2) AppMapping(fields[0], fields[1]) else null
                }
                .distinctBy { it.packageName }
                .toList()
        }

        fun encodeApps(mappings: List<AppMapping>): String {
            return buildString {
                appendLine("# <package> <space-id>")
                mappings.sortedBy { it.packageName }.forEach {
                    appendLine("${it.packageName} ${it.spaceId}")
                }
            }
        }
    }
}
