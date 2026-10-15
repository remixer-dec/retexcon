package com.remixer_dec.texture.core

/** Experimental BCn -> Vulkan -> AHardwareBuffer -> EGLImage bridge. */
object VulkanTextureInterop {
    init {
        System.loadLibrary("texture_lab")
    }

    private external fun nativeUploadBcToGl(
        glTexture: Int,
        vkFormat: Int,
        width: Int,
        height: Int,
        payload: ByteArray,
    ): String

    /**
     * Must be called on a thread where [glTexture] is owned by the current
     * GLES2 context. Returns a human-readable description of the chosen GPU.
     */
    fun uploadBcToCurrentGl(
        glTexture: Int,
        vkFormat: Int,
        width: Int,
        height: Int,
        payload: ByteArray,
    ): String {
        require(glTexture != 0) { "OpenGL texture name is invalid" }
        require(vkFormat in SUPPORTED_FORMATS) { "unsupported Vulkan BC format $vkFormat" }
        require(width > 0 && height > 0 && payload.isNotEmpty()) { "BC base level is empty" }
        return nativeUploadBcToGl(glTexture, vkFormat, width, height, payload)
    }

    // VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK and
    // VK_FORMAT_BC3_UNORM_BLOCK respectively.
    private val SUPPORTED_FORMATS = setOf(133, 135, 137)
}
