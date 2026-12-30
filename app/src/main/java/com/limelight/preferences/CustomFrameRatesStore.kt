package com.limelight.preferences

import android.content.Context

/**
 * 游戏菜单「常用帧率」的统一存储入口。
 *
 * 只保存整数 FPS 字符串。null 表示尚未配置，游戏菜单按原行为展示全部帧率；空集合同样视为未配置。
 * 常用项只影响游戏菜单的展示，不改变当前串流帧率，也不影响设置页的完整列表。
 */
object CustomFrameRatesStore {
    private const val PREFS_FILE = "custom_frame_rates"
    private const val PREFS_KEY = "favorite_frame_rates"
    private const val CUSTOM_KEY = "custom_frame_rates"

    /** 用户自行添加的帧率，按数值升序；只保留 1..1000 的整数。 */
    @Synchronized
    fun loadCustom(context: Context): List<String> =
        prefs(context).getStringSet(CUSTOM_KEY, null)
            ?.mapNotNull { it.toIntOrNull()?.takeIf { fps -> fps in 1..1000 }?.toString() }
            ?.distinct()
            ?.sortedBy { it.toInt() }
            .orEmpty()

    @Synchronized
    fun saveCustom(context: Context, custom: List<String>) {
        val values = custom
            .mapNotNull { it.toIntOrNull()?.takeIf { fps -> fps in 1..1000 }?.toString() }
            .distinct()
            .toSet()
        prefs(context).edit().putStringSet(CUSTOM_KEY, HashSet(values)).apply()
    }

    @Synchronized
    fun loadFavorites(context: Context): Set<String>? =
        prefs(context).getStringSet(PREFS_KEY, null)
            ?.filter { it.toIntOrNull()?.let { fps -> fps > 0 } == true }
            ?.toSet()

    @Synchronized
    fun saveFavorites(context: Context, favorites: Set<String>?) {
        val editor = prefs(context).edit()
        if (favorites == null) editor.remove(PREFS_KEY) else editor.putStringSet(PREFS_KEY, HashSet(favorites))
        editor.apply()
    }

    private fun prefs(context: Context) =
        context.applicationContext.getSharedPreferences(PREFS_FILE, Context.MODE_PRIVATE)
}
