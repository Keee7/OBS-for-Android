import { h } from 'vue'
import DefaultTheme from 'vitepress/theme'
import type { Theme } from 'vitepress'
import { searchTokenize } from '../search-tokenizer'
import './custom.css'

const HERO_BADGES = [
  { label: 'Android 10+', tone: 'green' },
  { label: 'arm64-v8a', tone: 'indigo' },
  { label: 'OBS Studio v33', tone: 'neutral' },
  {
    label: 'GPL-2.0-or-later',
    tone: 'emerald',
    href: 'https://github.com/Keee7/OBS-for-Android/blob/main/LICENSE',
  },
]

function renderHeroBadges() {
  return h(
    'div',
    { class: 'obs-hero-badges', 'aria-label': 'Project metadata' },
    HERO_BADGES.map((badge) =>
      badge.href
        ? h(
            'a',
            {
              class: ['obs-hero-badge', `obs-hero-badge--${badge.tone}`],
              href: badge.href,
              target: '_blank',
              rel: 'noopener noreferrer',
            },
            badge.label,
          )
        : h(
            'span',
            { class: ['obs-hero-badge', `obs-hero-badge--${badge.tone}`] },
            badge.label,
          ),
    ),
  )
}

function withClientTokenizer(data: any) {
  const search = data?.themeConfig?.search
  if (search?.provider !== 'local') return null
  if (search.options?.miniSearch?.options?.tokenize === searchTokenize) return null

  return {
    ...data,
    themeConfig: {
      ...data.themeConfig,
      search: {
        ...search,
        options: {
          ...search.options,
          miniSearch: {
            ...search.options?.miniSearch,
            options: {
              ...search.options?.miniSearch?.options,
              tokenize: searchTokenize,
            },
          },
        },
      },
    },
  }
}

export default {
  extends: DefaultTheme,
  Layout() {
    return h(DefaultTheme.Layout, null, {
      'home-hero-info-after': () => renderHeroBadges(),
    })
  },
  enhanceApp({ siteData }) {
    const patched = withClientTokenizer(siteData.value)
    if (patched) {
      siteData.value = patched
    }
  },
} satisfies Theme
