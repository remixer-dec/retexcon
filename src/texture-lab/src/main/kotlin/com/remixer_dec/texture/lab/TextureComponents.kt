package com.remixer_dec.texture.lab

import android.content.Context
import com.remixer_dec.texture.core.NativeTexconvReencoder
import com.remixer_dec.texture.core.TextureReencoder

object TextureComponents {
    fun createReencoder(context: Context): TextureReencoder = NativeTexconvReencoder(context)
}
