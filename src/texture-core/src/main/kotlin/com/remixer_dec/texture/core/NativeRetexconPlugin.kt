package com.remixer_dec.texture.core

import java.io.File

object NativeRetexconPlugin {
    fun load(file: File): String = NativeRetexcon.loadPlugin(file.absolutePath)

    fun reset() = NativeRetexcon.resetPlugin()
}
