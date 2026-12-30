---
sidebar_position: 4
---

# Go (`CGO_ENABLED=0`) ホストを構築・組み込む

`bindings/go` は `github.com/ebitengine/purego` を使った CGO 不要（`CGO_ENABLED=0`）のホストバインディングです。クロスビルドや単一バイナリ配布と相性が良く、Windows 上でも `float64` 引数（Win64 XMM レジスタ渡し）を含めて安全に動作します。

## 前提条件

- Go 1.25 以上
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 1. 共有ライブラリのパス指定

実行時は次の順序で `vivarium_ffi` を探索します。

1. 環境変数 `VIVARIUM_FFI_LIB`
2. 実行ファイルと同じディレクトリ
3. OS 標準の動的ライブラリ探索パス（`PATH` / `LD_LIBRARY_PATH` / `DYLD_LIBRARY_PATH`）

## 2. ハンドラとトランザクションを実装する

```go
package main

import (
	"encoding/binary"
	"encoding/json"
	"math"
	"strings"
	"sync"

	vivarium "github.com/YUKIKEDA/Vivarium/bindings/go"
	gen "github.com/YUKIKEDA/Vivarium/samples/go/generated"
)

type sampleHandler struct {
	mu     sync.Mutex
	nextID int32
	notes  []gen.Note
}

func (h *sampleHandler) NoteAdd(ctx *vivarium.RequestContext, text string) (gen.Note, error) {
	if strings.TrimSpace(text) == "" {
		return gen.Note{}, gen.NewStudioErrorError(
			"invalid text",
			gen.StudioErrorInvalidText{Reason: "text must not be empty"},
		)
	}
	h.mu.Lock()
	h.nextID++
	note := gen.Note{Id: h.nextID, Text: text}
	h.notes = append(h.notes, note)
	h.mu.Unlock()
	if b, err := json.Marshal(note); err == nil {
		_ = ctx.Host.PublishEventJSON(gen.EventNoteAdded, b)
	}
	return note, nil
}

func (h *sampleHandler) TensorAllocF32(ctx *vivarium.RequestContext, count int64, fill float32) (vivarium.TensorRef, error) {
	t, err := ctx.AllocTensor("f32", []int64{count}, false)
	if err != nil {
		return vivarium.TensorRef{}, err
	}
	defer t.Close()
	buf := t.Bytes()
	bits := math.Float32bits(fill)
	for i := 0; i+4 <= len(buf); i += 4 {
		binary.LittleEndian.PutUint32(buf[i:i+4], bits)
	}
	return *t.Descriptor(), nil
}
```

`SharedBlob.Bytes()` / `SharedTensor.Float32s()` のスライスは `Close()` が呼ばれると無効化されます。必ず `defer t.Close()` を使い、`Close()` 後にスライスを参照しないでください。

## 3. `NewHost` で起動する

```go
host, err := vivarium.NewHost(
	gen.SchemaJSON,
	func(ctx *vivarium.RequestContext, method string, payload []byte) ([]byte, error) {
		return gen.Dispatch(handler, ctx, method, payload)
	},
	&vivarium.HostOptions{WindowTitle: "Vivarium Go App"},
	handler,
)
if err != nil {
	panic(err)
}
defer host.Close()
if err := host.Start(); err != nil {
	panic(err)
}
```

`host.Close()` は実行中のリクエスト goroutine とトランザクション goroutine の完了を待ってからネイティブハンドルを破棄します。

## 静的検査・ビルド・サンプル実行

```bash
cd bindings/go
CGO_ENABLED=0 go vet ./...
CGO_ENABLED=0 go build ./...

cd ../../samples/go
CGO_ENABLED=0 go run .
```

- サンプル全体: `samples/go/main.go`
- API 詳細: [Go API リファレンス](../reference/api/go-sdk.md)
