package com.remixer_dec.texture.core

import java.io.File

object NativeTexconvPlugin {
    fun load(file: File): String = NativeTexconv.loadPlugin(file.absolutePath)

    fun reset() = NativeTexconv.resetPlugin()
}
