import type { SidebarsConfig } from "@docusaurus/plugin-content-docs";

const sidebars: SidebarsConfig = {
  guideSidebar: [
    "intro",
    "quickstart",
    "architecture",
    "schema-idl",
    {
      type: "category",
      label: "ホスト言語ガイド",
      items: [
        "hosts/host-rust",
        "hosts/host-csharp",
        "hosts/host-cpp",
        "hosts/host-go",
        "hosts/host-typescript",
      ],
    },
    "python-guest",
    "python-bundle",
  ],
};

export default sidebars;
