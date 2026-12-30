---
id: host-typescript
title: TypeScript / Electron ホストガイド
sidebar_position: 9
---

# TypeScript / Electron ホストガイド (`@vivarium/host`)

`bindings/typescript` は `koffi` による順方向 FFI のみを使用する Node.js / Electron バインディングです。

## 特徴

- `koffi.async` で `vivarium_host_wait_event` をワーカースレッド上で待機し、Node.js / Electron のイベントループをブロックしない
- 逆方向 JS コールバック (`koffi.register`) ゼロ
- リクエストごとの `AbortController` (`ctx.signal`) で協調キャンセルに対応
- **Electron V8 Sandbox 安全**: 生 `mmap` ポインタを外部 V8 `ArrayBuffer` でラップせず、`koffi.decode` / `koffi.encode` による安全なコピーヘルパー (`readBytes` / `writeBytes` / `readFloat32Array` / `writeFloat32Array`) を提供

## ビルド

```bash
cd bindings/typescript
npm ci
npm run build
```

サンプルは `samples/typescript/src/main.ts` を参照してください。
