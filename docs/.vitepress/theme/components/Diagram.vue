<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { withBase } from 'vitepress'

const props = defineProps({
  src: { type: String, required: true },
  alt: { type: String, required: true },
  caption: { type: String, default: '' }
})

const imageSrc = computed(() => withBase(props.src))
const open = ref(false)

function close() {
  open.value = false
}

function onKeydown(event: KeyboardEvent) {
  if (event.key === 'Escape') close()
}

watch(open, (value) => {
  if (typeof document !== 'undefined') {
    document.body.style.overflow = value ? 'hidden' : ''
  }
})

onMounted(() => window.addEventListener('keydown', onKeydown))

onBeforeUnmount(() => {
  window.removeEventListener('keydown', onKeydown)
  if (typeof document !== 'undefined') {
    document.body.style.overflow = ''
  }
})
</script>

<template>
  <figure class="rg-diagram">
    <button
      type="button"
      class="rg-diagram__trigger"
      :aria-label="`Enlarge diagram: ${alt}`"
      @click="open = true"
    >
      <img :src="imageSrc" :alt="alt" loading="lazy" />
      <span class="rg-diagram__hint" aria-hidden="true">Click to enlarge</span>
    </button>
    <figcaption v-if="caption">{{ caption }}</figcaption>
  </figure>

  <Teleport to="body">
    <div
      v-if="open"
      class="rg-viewer"
      role="dialog"
      aria-modal="true"
      :aria-label="alt"
      @click.self="close"
    >
      <section class="rg-viewer__dialog" @click.stop>
        <header class="rg-viewer__bar">
          <p>{{ caption || alt }}</p>
          <div class="rg-viewer__actions">
            <a :href="imageSrc" target="_blank" rel="noopener">Open SVG</a>
            <button type="button" aria-label="Close diagram viewer" @click="close">
              Close
            </button>
          </div>
        </header>
        <div class="rg-viewer__stage">
          <img :src="imageSrc" :alt="alt" />
        </div>
      </section>
    </div>
  </Teleport>
</template>
