// SPDX-License-Identifier: Apache-2.0
package dev.nsmount.manager

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            NSMountTheme {
                NsMountScreen(NsMountRepository(applicationContext))
            }
        }
    }
}

private val LightColors = lightColorScheme(
    primary = Color(0xFF315C7A),
    secondary = Color(0xFF526A5C),
    tertiary = Color(0xFF735A3C),
)

private val DarkColors = darkColorScheme(
    primary = Color(0xFF9CC7E8),
    secondary = Color(0xFFB7CCBC),
    tertiary = Color(0xFFE0C198),
)

@Composable
fun NSMountTheme(content: @Composable () -> Unit) {
    MaterialTheme(
        colorScheme = if (isSystemInDarkTheme()) DarkColors else LightColors,
        content = content,
    )
}
