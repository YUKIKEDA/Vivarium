// User documentation site for Vivarium (Japanese single-locale).
// Pages live in ../docs/guide as plain CommonMark so they render cleanly on GitHub too.
// Set VIVARIUM_SITE_FOR_FILES=1 to build the hash-routed offline copy packaged as vivarium-docs-<version>.zip.
const forFiles = process.env.VIVARIUM_SITE_FOR_FILES === '1';

/** @type {import('@docusaurus/types').Config} */
const config = {
  title: 'Vivarium',
  tagline: 'NativeAOT 対応・アウトオブプロセス Python プラグイン基盤（C# / C++）',
  url: 'https://yukikeda.github.io',
  baseUrl: forFiles ? '/' : '/Vivarium/',
  ...(forFiles ? { future: { experimental_router: 'hash' } } : {}),
  trailingSlash: true,
  clientModules: ['./src/clientModules/mermaidZoom.js'],
  onBrokenLinks: 'throw',
  onBrokenAnchors: 'throw',
  markdown: {
    format: 'detect',
    mermaid: true,
    hooks: {
      onBrokenMarkdownLinks: 'throw',
      onBrokenMarkdownImages: 'throw',
    },
  },
  i18n: {
    defaultLocale: 'ja',
    locales: ['ja'],
    localeConfigs: {
      ja: { label: '日本語', htmlLang: 'ja' },
    },
  },
  presets: [
    [
      'classic',
      /** @type {import('@docusaurus/preset-classic').Options} */
      ({
        docs: {
          path: '../docs/guide',
          routeBasePath: '/',
          sidebarPath: './sidebars.js',
        },
        blog: false,
        pages: false,
        theme: {
          customCss: './src/css/custom.css',
        },
      }),
    ],
  ],
  themes: [
    '@docusaurus/theme-mermaid',
    ...(forFiles
      ? []
      : [
          [
            '@easyops-cn/docusaurus-search-local',
            {
              docsDir: '../docs/guide',
              docsRouteBasePath: '/',
              indexBlog: false,
              indexPages: false,
              language: ['ja', 'en'],
              hashed: true,
            },
          ],
        ]),
  ],
  plugins: [
    // @docusaurus/theme-mermaid imports optional @mermaid-js/layout-elk behind a false flag,
    // and webpack still attempts to resolve it under pnpm. Alias it away while unused.
    () => ({
      name: 'vivarium-no-mermaid-elk',
      configureWebpack: (_config, isServer) =>
        isServer ? {} : { resolve: { alias: { '@mermaid-js/layout-elk': false } } },
    }),
  ],
  themeConfig: {
    colorMode: { respectPrefersColorScheme: true },
    prism: { additionalLanguages: ['csharp', 'python', 'json', 'powershell', 'bash'] },
    navbar: {
      title: 'Vivarium',
      logo: { alt: 'Vivarium', src: 'img/logo.svg' },
      items: [
        { href: 'https://github.com/YUKIKEDA/Vivarium', label: 'GitHub', position: 'right' },
      ],
    },
  },
};

export default config;
