---
sidebar_position: 4
---

# Go (`CGO_ENABLED=0`) ホストを構築・組み込む

`bindings/go` は `github.com/ebitengine/purego` を使った CGO 不要（`CGO_ENABLED=0`）のホストバインディングです。クロスビルドや単一バイナリ配布と相性が良く、Windows 上でも `float64` 引数（Win64 XMM レジスタ渡し）を含めて安全に動作します。

## 前提条件

- Go 1.25 以上
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 1. 共有ライブラリの探索順序

実行時は次の順序で `vivarium_ffi` を探索します。

1. 環境変数 `VIVARIUM_FFI_LIB`
2. 環境変数 `VIVARIUM_FFI_LIB_DIR`
3. 実行ファイルと同じディレクトリおよび `lib/` サブディレクトリ
4. カレントディレクトリから最大 5 階層上位までのディレクトリ（および `target/{release,debug}/`）
5. 標準インストール先（Unix: `~/.local/lib`, `/usr/local/lib`, `/opt/homebrew/lib` / Windows: `%LOCALAPPDATA%\Vivarium\bin`）
6. OS 標準の動的ライブラリ探索パス（`PATH` / `LD_LIBRARY_PATH` / `DYLD_LIBRARY_PATH`）

## 2. `Contract` で契約を定義してハンドラを実装する

`vivarium.NewContract` に構造体・列挙型・タグ付きユニオン・イベント・コマンド・クエリを登録します。`vivarium:"default=..."` タグを使うと、省略フィールドの既定値が `SchemaIr` と実行時デコーダの両方に反映されます。

```go
package main

import (
	"encoding/binary"
	"math"
	"strings"
	"sync"

	vivarium "github.com/YUKIKEDA/Vivarium/bindings/go"
)

type Note struct {
	ID   int32  `json:"id"`
	Text string `json:"text"`
}

type StudioError interface{ isStudioError() }
type InvalidText struct {
	Reason string `json:"reason"`
}
func (InvalidText) isStudioError() {}

func main() {
	var mu sync.Mutex
	var nextID int32
	var notes []Note

	contract := vivarium.NewContract("studio")
	vivarium.RegisterUnion[StudioError](contract, "StudioError", vivarium.Variant[InvalidText]("InvalidText"))
	vivarium.RegisterEvent[Note](contract, "note.added", "Fired when a note is added.")

	contract.Command("note.add", func(ctx *vivarium.RequestContext, text string) (Note, error) {
		if strings.TrimSpace(text) == "" {
			return Note{}, contract.Fault(InvalidText{Reason: "text must not be empty"}, "invalid text")
		}
		mu.Lock()
		nextID++
		note := Note{ID: nextID, Text: text}
		notes = append(notes, note)
		mu.Unlock()
		_ = contract.PublishEvent(ctx.Host, "note.added", note)
		return note, nil
	}, vivarium.Arg("text"), vivarium.WithThrows[StudioError]())

	contract.Command("tensor.alloc_f32", func(ctx *vivarium.RequestContext, count int64, fill float32) (vivarium.TensorRef, error) {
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
	}, vivarium.Arg("count"), vivarium.Arg("fill"))

	if err := contract.ExportPythonSDK("./sdk_out"); err != nil {
		panic(err)
	}
	host, err := contract.NewHost(&vivarium.HostOptions{WindowTitle: "Vivarium Go App"}, nil)
	if err != nil {
		panic(err)
	}
	defer host.Close()
	if err := host.Start(); err != nil {
		panic(err)
	}
}
```

`SharedBlob.Bytes()` / `SharedTensor.Float32s()` のスライスは `Close()` が呼ばれると無効化されます。必ず `defer t.Close()` を使い、`Close()` 後にスライスを参照しないでください。`host.Close()` は実行中のリクエスト goroutine とトランザクション goroutine の完了を待ってからネイティブハンドルを破棄します。

## 静的検査・ビルド・サンプル実行

```bash
cd bindings/go
CGO_ENABLED=0 go vet ./...
CGO_ENABLED=0 go test ./...
CGO_ENABLED=0 go build ./...

cd ../../samples/go
CGO_ENABLED=0 go run .
```

- サンプル全体: `samples/go/main.go`
- API 詳細: [Go API リファレンス](../reference/api/go-sdk.md)
