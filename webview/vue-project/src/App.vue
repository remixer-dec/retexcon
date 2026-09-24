<script setup lang="ts">
import { ref } from 'vue'

const title = 'Hello from Vite + Vue'
const count = ref(0)
</script>

<template>
  <main>
    <h1>{{ title }}</h1>
    <button @click="count++">Tapped {{ count }} times</button>
  </main>
</template>
