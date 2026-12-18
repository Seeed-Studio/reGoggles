import type { Theme } from 'vitepress'
import DefaultTheme from 'vitepress/theme'
import Diagram from './components/Diagram.vue'
import './custom.css'

export default {
  extends: DefaultTheme,
  enhanceApp({ app }) {
    app.component('Diagram', Diagram)
  }
} satisfies Theme
