import type { Config } from "@docusaurus/types";
import type * as Preset from "@docusaurus/preset-classic";

const forFiles = process.env.VIVARIUM_SITE_FOR_FILES === "1";

const config: Config = {
  title: "Vivarium",
  tagline: "多言語ホストと Python プラグインをつなぐアウトオブプロセス基盤",
  url: "https://yukikeda.github.io",
  baseUrl: forFiles ? "/" : "/Vivarium/",
  ...(forFiles ? { future: { experimental_router: "hash" as const } } : {}),
  trailingSlash: true,
  clientModules: ["./src/clientModules/mermaidZoom.js"],
  onBrokenLinks: "throw",
  onBrokenAnchors: "throw",
  markdown: {
    format: "detect",
    mermaid: true,
    hooks: {
      onBrokenMarkdownLinks: "throw",
      onBrokenMarkdownImages: "throw",
    },
  },
  i18n: {
    defaultLocale: "ja",
    locales: ["ja"],
    localeConfigs: {
      ja: { label: "日本語", htmlLang: "ja" },
    },
  },
  presets: [
    [
      "classic",
      {
        docs: {
          path: "../docs/guide",
          routeBasePath: "/",
          sidebarPath: "./sidebars.ts",
        },
        blog: false,
        pages: false,
        theme: {
          customCss: "./src/css/custom.css",
        },
      } satisfies Preset.Options,
    ],
  ],
  themes: [
    "@docusaurus/theme-mermaid",
    ...(forFiles
      ? []
      : [
          [
            "@easyops-cn/docusaurus-search-local",
            {
              docsDir: "../docs/guide",
              docsRouteBasePath: "/",
              indexBlog: false,
              indexPages: false,
              language: ["ja", "en"],
              hashed: true,
            },
          ],
        ]),
  ],
  themeConfig: {
    colorMode: { respectPrefersColorScheme: true },
    prism: {
      additionalLanguages: [
        "rust",
        "csharp",
        "cpp",
        "go",
        "python",
        "toml",
        "json",
        "powershell",
        "bash",
      ],
    },
    navbar: {
      title: "Vivarium",
      logo: { alt: "Vivarium", src: "img/logo.svg" },
      items: [
        {
          type: "docSidebar",
          sidebarId: "guideSidebar",
          position: "left",
          label: "ドキュメント",
        },
        {
          href: "https://github.com/YUKIKEDA/Vivarium",
          label: "GitHub",
          position: "right",
        },
      ],
    },
    footer: {
      style: "dark",
      copyright: `Copyright © ${new Date().getFullYear()} Vivarium`,
    },
  } satisfies Preset.ThemeConfig,
};

export default config;
