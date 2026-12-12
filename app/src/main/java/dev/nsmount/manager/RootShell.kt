// SPDX-License-Identifier: Apache-2.0
package dev.nsmount.manager

import java.util.concurrent.TimeUnit

data class RootResult(val exitCode: Int, val output: String) {
    val ok: Boolean get() = exitCode == 0
}

/**
 * Runs a fixed shell script through `su`. User-controlled values must never be
 * interpolated as shell syntax; callers should base64-encode data and use
 * shell-escaped paths built from validated IDs.
 */
class RootShell {
    fun run(script: String, timeoutSeconds: Long = 30): RootResult {
        return try {
            val process = ProcessBuilder("su", "-c", "sh")
                .redirectErrorStream(true)
                .start()
            process.outputStream.bufferedWriter().use { writer ->
                writer.write(script)
                if (!script.endsWith("\n")) writer.write("\n")
                writer.write("exit\n")
            }
            var output = ""
            val reader = Thread {
                output = process.inputStream.bufferedReader().readText()
            }.also { it.start() }
            if (!process.waitFor(timeoutSeconds, TimeUnit.SECONDS)) {
                process.destroyForcibly()
                reader.join(2000)
                return RootResult(-1, "root shell timed out")
            }
            reader.join(2000)
            RootResult(process.exitValue(), output)
        } catch (error: Exception) {
            RootResult(-1, error.message ?: error.javaClass.simpleName)
        }
    }
}

fun shellQuote(value: String): String = "'" + value.replace("'", "'\\''") + "'"
