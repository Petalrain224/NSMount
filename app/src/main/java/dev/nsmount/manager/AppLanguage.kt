// SPDX-License-Identifier: Apache-2.0
package dev.nsmount.manager

import android.content.Context
import android.content.res.Configuration
import androidx.annotation.StringRes
import java.util.Locale

enum class AppLanguage(
    val tag: String,
    @StringRes val labelRes: Int,
) {
    SYSTEM("", R.string.language_system),
    ENGLISH("en", R.string.language_english),
    SIMPLIFIED_CHINESE("zh-CN", R.string.language_chinese);

    companion object {
        private const val PREFS_NAME = "nsmount_manager"
        private const val KEY_LANGUAGE = "app_language"

        fun current(context: Context): AppLanguage {
            val tag = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getString(KEY_LANGUAGE, "") ?: ""
            return entries.firstOrNull { it.tag == tag } ?: SYSTEM
        }

        fun select(context: Context, language: AppLanguage) {
            context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .edit()
                .putString(KEY_LANGUAGE, language.tag)
                .apply()
        }
    }
}

fun Context.withSelectedLanguage(): Context {
    val language = AppLanguage.current(this)
    if (language == AppLanguage.SYSTEM) {
        Locale.setDefault(resources.configuration.locales[0])
        return this
    }
    val locale = Locale.forLanguageTag(language.tag)
    Locale.setDefault(locale)
    val configuration = Configuration(resources.configuration)
    configuration.setLocale(locale)
    return createConfigurationContext(configuration)
}
