---
id: host-go
title: Go ホストガイド (CGO_ENABLED=0)
sidebar_position: 8
---

# Go ホストガイド (`CGO_ENABLED=0`)

`bindings/go` は `github.com/ebitengine/purego` を用いた **CGO 不要 (`CGO_ENABLED=0`)・`NewCallback` ゼロ** のバインディングです。

## 特徴

- Windows でも `purego.RegisterLibFunc` を利用するため、Win64 ABI の `float64` (XMM レジスタ渡し) を正しく処理
- goroutine イベントループでリクエストを並列ディスパッチし、リクエストごとに `context.Context` を発行
- `SharedBlob.Bytes()` / `SharedTensor.Float32s()` は `unsafe.Slice` によるゼロコピーアクセス (`Close()` 後は `nil` を返して UAF を防止)

## ビルド

```bash
CGO_ENABLED=0 go build ./...
```

サンプルは `samples/go/main.go` を参照してください。
