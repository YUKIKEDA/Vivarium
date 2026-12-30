import type { Config } from "@docusaurus/types";
import type * as Preset from "@docusaurus/preset-classic";

const forFiles = process.env.VIVARIUM_SITE_FOR_FILES === "1";

const config: Config = {
  title: "Vivarium",
  tagline: "Rust コア + Poll C99 ABI による多言語 Python プラグイン基盤",
  url: "https://yukikeda.github.io",
  baseUrl: forFiles ? "/" : "/Vivarium/",
  ...(forFiles ? { future: { experimental_router: "hash" as const } } : {}),
  onBrokenLinks: "throw",
  markdown: {
    mermaid: true,
    hooks: {
      onBrokenMarkdownLinks: "throw",
    },
  },
  themes: ["@docusaurus/theme-mermaid"],
  i18n: {
    defaultLocale: "ja",
    locales: ["ja"],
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
        theme: {
          customCss: "./src/css/custom.css",
        },
      } satisfies Preset.Options,
    ],
  ],
  themeConfig: {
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
