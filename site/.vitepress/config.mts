import { defineConfig } from 'vitepress'

const rawBase = process.env.YX_BASE || '/'
const base = rawBase.endsWith('/') ? rawBase : rawBase + '/'
const publicFile = (name: string) => base + name.replace(/^\//, '')

const siteTitle = 'Yukino-XNU'
const zhDescription = '在非 Apple ARM64 的联发科硬件上运行 iOS 和 macOS 操作系统。'
const enDescription = 'Run iOS and macOS on non-Apple ARM64 MediaTek hardware.'

const socialLinks = [
  { icon: 'github', link: 'https://github.com/Yukino-XNU/YukinoXNU' },
]

const zhNav = [
  { text: '设备', link: '/devices/' },
  { text: '构建与启动', link: '/guide/building' },
  { text: '参考', link: '/reference/commands' },
  { text: '更新', link: '/changelog' },
]

const enNav = [
  { text: 'Devices', link: '/en/devices/' },
  { text: 'Build and boot', link: '/en/guide/building' },
  { text: 'Reference', link: '/en/reference/commands' },
  { text: 'Changelog', link: '/en/changelog' },
]

const zhBuildSidebar = [
  {
    text: '构建与启动',
    collapsed: false,
    items: [
      { text: '设备移植流程', link: '/guide/porting-flow' },
      { text: '构建', link: '/guide/building' },
      { text: '启动', link: '/guide/booting' },
      { text: '刷机', link: '/guide/flashing' },
      { text: '调试', link: '/guide/debugging' },
      {
        text: '架构',
        collapsed: false,
        items: [
          { text: '启动链', link: '/architecture/boot-chain' },
          { text: 'LK2nd', link: '/architecture/lk2nd' },
          { text: 'XNU', link: '/architecture/xnu' },
          { text: '内存', link: '/architecture/memory' },
        ],
      },
    ],
  },
]

const zhSidebar = {
  '/devices/': [
    {
      text: '设备',
      items: [
        { text: '设备列表', link: '/devices/' },
        { text: 'Xiaomi 13T Pro / Redmi K60 Ultra', link: '/devices/corot' },
        { text: 'Redmi Note 12T Pro', link: '/devices/pearl' },
        { text: 'Redmi Note 9', link: '/devices/cannon' },
        { text: 'Redmi Note 13 Pro+', link: '/devices/zircon' },
        { text: 'QEMU virt', link: '/devices/qemu-virt' },
      ],
    },
  ],
  '/guide/': zhBuildSidebar,
  '/architecture/': zhBuildSidebar,
  '/reference/': [
    {
      text: '参考',
      items: [
        { text: '启动参数', link: '/reference/boot-arguments' },
        { text: '命令', link: '/reference/commands' },
        { text: '输出布局', link: '/reference/output-layout' },
      ],
    },
  ],
  '/changelog': [
    {
      text: '更新',
      items: [{ text: '变更记录', link: '/changelog' }],
    },
  ],
}

const enBuildSidebar = [
  {
    text: 'Build and boot',
    collapsed: false,
    items: [
      { text: 'Device porting flow', link: '/en/guide/porting-flow' },
      { text: 'Building', link: '/en/guide/building' },
      { text: 'Booting', link: '/en/guide/booting' },
      { text: 'Flashing', link: '/en/guide/flashing' },
      { text: 'Debugging', link: '/en/guide/debugging' },
      {
        text: 'Architecture',
        collapsed: false,
        items: [
          { text: 'Boot chain', link: '/en/architecture/boot-chain' },
          { text: 'LK2nd', link: '/en/architecture/lk2nd' },
          { text: 'XNU', link: '/en/architecture/xnu' },
          { text: 'Memory', link: '/en/architecture/memory' },
        ],
      },
    ],
  },
]

const enSidebar = {
  '/en/devices/': [
    {
      text: 'Devices',
      items: [
        { text: 'Device list', link: '/en/devices/' },
        { text: 'Xiaomi 13T Pro / Redmi K60 Ultra', link: '/en/devices/corot' },
        { text: 'Redmi Note 12T Pro', link: '/en/devices/pearl' },
        { text: 'Redmi Note 9', link: '/en/devices/cannon' },
        { text: 'Redmi Note 13 Pro+', link: '/en/devices/zircon' },
        { text: 'QEMU virt', link: '/en/devices/qemu-virt' },
      ],
    },
  ],
  '/en/guide/': enBuildSidebar,
  '/en/architecture/': enBuildSidebar,
  '/en/reference/': [
    {
      text: 'Reference',
      items: [
        { text: 'Boot arguments', link: '/en/reference/boot-arguments' },
        { text: 'Commands', link: '/en/reference/commands' },
        { text: 'Output layout', link: '/en/reference/output-layout' },
      ],
    },
  ],
  '/en/changelog': [
    {
      text: 'Changelog',
      items: [{ text: 'Changes', link: '/en/changelog' }],
    },
  ],
}

const zhSearch = {
  provider: 'local',
  options: {
    translations: {
      button: {
        buttonText: '搜索',
        buttonAriaLabel: '搜索',
      },
      modal: {
        displayDetails: '显示详细列表',
        resetButtonTitle: '重置搜索',
        backButtonTitle: '关闭搜索',
        noResultsText: '没有找到结果',
        footer: {
          selectText: '选择',
          selectKeyAriaLabel: '回车',
          navigateText: '切换',
          navigateUpKeyAriaLabel: '上箭头',
          navigateDownKeyAriaLabel: '下箭头',
          closeText: '关闭',
          closeKeyAriaLabel: 'Esc',
        },
      },
    },
  },
}

const enSearch = {
  provider: 'local',
  options: {
    translations: {
      button: {
        buttonText: 'Search',
        buttonAriaLabel: 'Search',
      },
      modal: {
        displayDetails: 'Display detailed list',
        resetButtonTitle: 'Reset search',
        backButtonTitle: 'Close search',
        noResultsText: 'No results for',
        footer: {
          selectText: 'to select',
          selectKeyAriaLabel: 'enter',
          navigateText: 'to navigate',
          navigateUpKeyAriaLabel: 'up arrow',
          navigateDownKeyAriaLabel: 'down arrow',
          closeText: 'to close',
          closeKeyAriaLabel: 'escape',
        },
      },
    },
  },
}

const enThemeConfig = {
  nav: enNav,
  sidebar: enSidebar,
  search: enSearch,
  skipToContentLabel: 'Skip to content',
  returnToTopLabel: 'Return to top',
  sidebarMenuLabel: 'Menu',
  darkModeSwitchLabel: 'Appearance',
  lightModeSwitchTitle: 'Switch to light theme',
  darkModeSwitchTitle: 'Switch to dark theme',
  langMenuLabel: 'Change language',
  editLink: {
    pattern: 'https://github.com/Yukino-XNU/YukinoXNU/edit/main/site/:path',
    text: 'Edit this page on GitHub',
  },
  footer: {
    message: 'Experimental project. No Apple firmware, IPSW, or userland images are provided.',
    copyright: 'Copyright 2026 Yukino-XNU contributors',
  },
  outline: {
    level: [2, 3],
    label: 'On this page',
  },
  lastUpdated: {
    text: 'Last updated',
    formatOptions: { dateStyle: 'medium', timeStyle: 'short' },
  },
  docFooter: {
    prev: 'Previous page',
    next: 'Next page',
  },
}

export default defineConfig({
  base,
  lang: 'zh-CN',
  title: siteTitle,
  description: zhDescription,
  cleanUrls: true,
  lastUpdated: true,
  appearance: true,
  head: [
    ['link', { rel: 'icon', type: 'image/png', href: publicFile('logo-64.png') }],
    ['link', { rel: 'apple-touch-icon', href: publicFile('logo-192.png') }],
    ['link', { rel: 'preconnect', href: 'https://cdn-font.hyperos.mi.com' }],
    ['link', { rel: 'preconnect', href: 'https://cdn-file.hyperos.mi.com' }],
    [
      'link',
      {
        rel: 'stylesheet',
        href: 'https://cdn-font.hyperos.mi.com/font/css?family=MiSans_VF:VF:Chinese_Simplify,Latin&display=swap',
      },
    ],
    ['meta', { name: 'theme-color', content: '#ffffff' }],
    [
      'script',
      {},
      `const bootA11y = () => {
  let scheduled = false
  const apply = () => {
    const themeColor = document.querySelector('meta[name="theme-color"]')
    if (themeColor) {
      themeColor.setAttribute(
        'content',
        document.documentElement.classList.contains('dark') ? '#1b1b1f' : '#ffffff'
      )
    }
    const content = document.getElementById('VPContent')
    if (content) {
      if (document.querySelector('main:not(#VPContent)')) content.removeAttribute('role')
      else content.setAttribute('role', 'main')
    }
    const search = document.querySelector('.DocSearch-Button')
    if (search) search.removeAttribute('aria-label')
    const isEn = document.documentElement.lang.toLowerCase().startsWith('en') || location.pathname.includes('/en/')
    const labels = isEn
      ? [
          ['#main-nav-aria-label', 'Main navigation'],
          ['#sidebar-aria-label', 'Sidebar navigation'],
          ['#doc-footer-aria-label', 'Pagination'],
          ['#doc-outline-aria-label', 'On this page'],
        ]
      : [
          ['#main-nav-aria-label', '主导航'],
          ['#sidebar-aria-label', '侧边栏导航'],
          ['#doc-footer-aria-label', '分页导航'],
          ['#doc-outline-aria-label', '本页目录'],
        ]
    for (const [selector, text] of labels) {
      const node = document.querySelector(selector)
      if (node && node.textContent !== text) node.textContent = text
    }
  }
  const schedule = () => {
    if (scheduled) return
    scheduled = true
    requestAnimationFrame(() => { scheduled = false; apply() })
  }
  apply()
  setTimeout(apply, 300)
  setTimeout(apply, 1500)
  if (document.body) new MutationObserver(schedule).observe(document.body, { childList: true, subtree: true })
  new MutationObserver(() => {
    const themeColor = document.querySelector('meta[name="theme-color"]')
    if (themeColor) themeColor.setAttribute('content', document.documentElement.classList.contains('dark') ? '#1b1b1f' : '#ffffff')
  }).observe(document.documentElement, { attributes: true, attributeFilter: ['class'] })
}
if (document.readyState === 'complete') {
  setTimeout(bootA11y, 200)
} else {
  window.addEventListener('load', () => setTimeout(bootA11y, 200), { once: true })
}`,
    ],
    ['meta', { property: 'og:type', content: 'website' }],
    ['meta', { property: 'og:title', content: siteTitle }],
    ['meta', { property: 'og:description', content: zhDescription }],
  ],
  srcExclude: ['README.md'],
  markdown: {
    lineNumbers: true,
  },
  locales: {
    root: {
      label: '简体中文',
      lang: 'zh-CN',
    },
    en: {
      label: 'English',
      lang: 'en-US',
      link: '/en/',
      title: siteTitle,
      description: enDescription,
      themeConfig: enThemeConfig,
    },
  },
  themeConfig: {
    logo: '/logo.jpg',
    siteTitle,
    skipToContentLabel: '跳到正文',
    returnToTopLabel: '回到顶部',
    sidebarMenuLabel: '菜单',
    darkModeSwitchLabel: '外观',
    lightModeSwitchTitle: '切换到浅色',
    darkModeSwitchTitle: '切换到深色',
    langMenuLabel: '切换语言',
    nav: zhNav,
    sidebar: zhSidebar,
    search: zhSearch,
    socialLinks,
    editLink: {
      pattern: 'https://github.com/Yukino-XNU/YukinoXNU/edit/main/site/:path',
      text: '在 GitHub 上编辑此页',
    },
    footer: {
      message: '实验性项目，不提供任何 Apple 固件、IPSW 或用户态镜像。',
      copyright: 'Copyright 2026 Yukino-XNU contributors',
    },
    outline: {
      level: [2, 3],
      label: '本页内容',
    },
    lastUpdated: {
      text: '最后更新',
      formatOptions: { dateStyle: 'medium', timeStyle: 'short' },
    },
    docFooter: {
      prev: '上一页',
      next: '下一页',
    },
  },
})
