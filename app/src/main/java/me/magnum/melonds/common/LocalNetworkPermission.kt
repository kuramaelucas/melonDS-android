package me.magnum.melonds.common

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import androidx.core.content.ContextCompat

/**
 * Starting in Android 17, apps that target it can only reach other devices in the local network (which multiplayer requires)
 * if the user grants them the local network permission. Without it, connections time out and UDP sockets fail with EPERM.
 */
object LocalNetworkPermission {

    private const val ANDROID_17 = 37

    const val PERMISSION = Manifest.permission.ACCESS_LOCAL_NETWORK

    val isRequired get() = Build.VERSION.SDK_INT >= ANDROID_17

    fun isGranted(context: Context): Boolean {
        return !isRequired || ContextCompat.checkSelfPermission(context, PERMISSION) == PackageManager.PERMISSION_GRANTED
    }
}
