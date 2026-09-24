import { defineConfig } from 'vite'
import vue from '@vitejs/plugin-vue'

// base: './' so the built index.html works from file:///android_asset/...
export default defineConfig({
  plugins: [vue()],
  base: './',
  define: {
    // This starter uses only the Composition API (<script setup>).
    __VUE_OPTIONS_API__: 'false',
  },
  build: {
    target: 'es2020',
    cssCodeSplit: false,
    assetsInlineLimit: 4096,
    rollupOptions: {
      output: { inlineDynamicImports: true },
    },
  },
})
