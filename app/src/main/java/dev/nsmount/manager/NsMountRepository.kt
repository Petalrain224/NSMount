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
    private val moduleMappedPackagesPath = "$moduleDir/mapped_packages.conf"
    private val dataRootMappedPackagesPath = "$dataRoot/mapped_packages.conf"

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
        if (!result.ok) throw IllegalStateException(result.output.ifBlank { "cannot list spaces" })
        result.output.lineSequence()
            .map { it.trim() }
            .filter { spaceIdRegex.matches(it) }
            .sorted()
            .toList()
    }

    suspend fun createSpace(spaceId: String) = withContext(Dispatchers.IO) {
        require(spaceIdRegex.matches(spaceId)) { "invalid space id" }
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
        requireOk(result, "create space")
    }

    suspend fun deleteSpace(spaceId: String) = withContext(Dispatchers.IO) {
        require(spaceIdRegex.matches(spaceId)) { "invalid space id" }
        val result = shell.run(
            """
            set -e
            [ ! -e ${shellQuote("$spacesPath/$spaceId")} ] || rm -rf ${shellQuote("$spacesPath/$spaceId")}
            """.trimIndent()
        )
        requireOk(result, "delete space")
    }

    suspend fun readMountsConf(spaceId: String): String = withContext(Dispatchers.IO) {
        require(spaceIdRegex.matches(spaceId)) { "invalid space id" }
        val path = "$spacesPath/$spaceId/mounts.conf"
        val result = shell.run(
            """
            if [ -f ${shellQuote(path)} ]; then cat ${shellQuote(path)}; fi
            """.trimIndent()
        )
        requireOk(result, "read mounts.conf")
        result.output
    }

    suspend fun writeMountsConf(spaceId: String, content: String) = withContext(Dispatchers.IO) {
        require(spaceIdRegex.matches(spaceId)) { "invalid space id" }
        mkdirs(spacesPath)
        writeFileAtomic("$spacesPath/$spaceId/mounts.conf", content)
    }

    suspend fun readApps(): List<AppMapping> = withContext(Dispatchers.IO) {
        val result = shell.run(
            """
            if [ -f ${shellQuote(appsPath)} ]; then cat ${shellQuote(appsPath)}; fi
            """.trimIndent()
        )
        requireOk(result, "read apps.conf")
        parseApps(result.output)
    }

    suspend fun writeApps(mappings: List<AppMapping>) = withContext(Dispatchers.IO) {
        mkdirs(dataRoot)
        writeFileAtomic(appsPath, encodeApps(mappings), "600")
        // Zygisk reads this readable snapshot during preAppSpecialize to avoid
        // doing any companion/namespace work for unmapped packages. The root
        // daemon still re-reads apps.conf before authorizing every mount.
        writeMappedPackagesSnapshot(mappings)
    }

    suspend fun readDaemonLog(): String = withContext(Dispatchers.IO) {
        val logPath = "$dataRoot/daemon.log"
        val result = shell.run(
            """
            if [ -f ${shellQuote(logPath)} ]; then tail -c 65536 ${shellQuote(logPath)}; fi
            """.trimIndent()
        )
        requireOk(result, "read daemon log")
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
        requireOk(result, "start daemon")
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
        requireOk(result, "stop daemon")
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
        requireOk(result, "prepare directory")
    }

    private fun writeMappedPackagesSnapshot(mappings: List<AppMapping>) {
        val moduleExists = shell.run("test -d ${shellQuote(moduleDir)}")
        if (!moduleExists.ok) {
            throw IllegalStateException("NSMount module directory not found: $moduleDir")
        }
        val content = buildString {
            mappings.sortedBy { it.packageName }
                .distinctBy { it.packageName }
                .forEach { appendLine(it.packageName) }
        }
        // Write the always-writable data-root copy first so a read-only or
        // restricted module directory cannot leave the fallback stale.
        val snapshotPaths = listOf(dataRootMappedPackagesPath, moduleMappedPackagesPath)

        val prepare = shell.run(
            """
            set -e
            mkdir -p ${shellQuote(dataRoot)}
            chown 0:0 ${shellQuote(dataRoot)}
            chmod 0700 ${shellQuote(dataRoot)}
            chmod 0755 ${shellQuote(moduleDir)}
            chown 0:0 ${shellQuote(moduleDir)}
            if command -v chcon >/dev/null 2>&1; then
              chcon u:object_r:system_file:s0 ${shellQuote(moduleDir)} 2>/dev/null || true
            fi
            """.trimIndent()
        )
        requireOk(prepare, "prepare mapped-package snapshot directory")

        snapshotPaths.forEach { path ->
            writeFileAtomic(
                path,
                content,
                mode = "644",
                selinuxContext = "u:object_r:system_file:s0",
            )
            // Verification catches a failed rename or a read-only module mount
            // instead of silently leaving the Zygisk pre-filter with stale data.
            val verify = shell.run("cat ${shellQuote(path)}")
            requireOk(verify, "verify mapped-package snapshot $path")
            if (verify.output != content) {
                throw IllegalStateException(
                    "mapped-package snapshot verification failed: $path"
                )
            }
        }
    }

    private fun writeFileAtomic(
        path: String,
        content: String,
        mode: String = "600",
        selinuxContext: String? = null,
    ) {
        val parent = path.substringBeforeLast('/')
        val encoded = Base64.encodeToString(content.toByteArray(Charsets.UTF_8), Base64.NO_WRAP)
        val tempPrefix = shellQuote("$parent/.nsmount.tmp.")
        val contextCommand = if (selinuxContext == null) "" else """
            if command -v chcon >/dev/null 2>&1; then
              chcon ${shellQuote(selinuxContext)} "${'$'}tmp" 2>/dev/null || true
            fi
        """.trimIndent()
        val result = shell.run(
            """
            set -e
            umask 077
            mkdir -p ${shellQuote(parent)}
            tmp=${tempPrefix}${'$'}${'$'}
            trap 'rm -f "${'$'}tmp"' EXIT
            printf '%s' '$encoded' | base64 -d > "${'$'}tmp"
            chown 0:0 "${'$'}tmp"
            chmod $mode "${'$'}tmp"
            $contextCommand
            mv -f "${'$'}tmp" ${shellQuote(path)}
            trap - EXIT
            """.trimIndent()
        )
        requireOk(result, "write configuration")
    }

    private fun requireOk(result: RootResult, action: String) {
        if (!result.ok) {
            val detail = result.output.trim().ifBlank { "exit ${result.exitCode}" }
            throw IllegalStateException("$action failed: $detail")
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
