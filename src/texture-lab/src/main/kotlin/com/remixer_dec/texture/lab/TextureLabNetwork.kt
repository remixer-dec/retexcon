package com.remixer_dec.texture.lab

import java.net.Inet4Address
import java.net.NetworkInterface

data class TextureLabNetworkInterface(
    val name: String,
    val address: String,
) {
    val label: String get() = "$name — $address"
}

object TextureLabNetwork {
    fun interfaces(): List<TextureLabNetworkInterface> {
        val result = mutableListOf<TextureLabNetworkInterface>()
        val all = runCatching { NetworkInterface.getNetworkInterfaces() }.getOrNull() ?: return emptyList()
        while (all.hasMoreElements()) {
            val network = all.nextElement()
            if (!runCatching { network.isUp }.getOrDefault(false)) continue
            val addresses = network.inetAddresses
            while (addresses.hasMoreElements()) {
                val address = addresses.nextElement()
                if (address !is Inet4Address || address.isLoopbackAddress || address.isLinkLocalAddress) continue
                val hostAddress = address.hostAddress ?: continue
                result += TextureLabNetworkInterface(network.displayName ?: network.name, hostAddress)
            }
        }
        return result.distinctBy { it.address }.sortedBy { it.address }
    }
}
