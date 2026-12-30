---
id: intro
title: 概要と設計思想
sidebar_position: 1
slug: /
---

# Vivarium v2 概要

Vivarium v2 は、ネイティブ / マネージド / Web 系デスクトップアプリに **型安全かつ高速な Python プラグイン実行環境** を組み込むためのフレームワークです。

## なぜゼロベースで Rust コアに統合したか

v1 ではホスト言語ごとに IPC・フレーミング・共有メモリ・Python プロビジョニングが分散していました。v2 では、これらをすべて `crates/vivarium-core` と `crates/vivarium-python` に集約し、薄い **Poll C99 ABI (`vivarium_ffi`)** 経由で全 5 ホスト言語へ提供します。

```mermaid
flowchart TB
    subgraph Hosts["Host Languages (Thin Bindings)"]
        Rust["Rust (vivarium)"]
        CS["C# (.NET 8 NativeAOT)"]
        CPP["C++20 (Header-only)"]
        GO["Go (CGO_ENABLED=0)"]
        TS["TypeScript (koffi / Electron)"]
    end
    subgraph Native["Unified Native Core (Rust)"]
        FFI["vivarium_ffi (Poll C99 ABI)"]
        CORE["vivarium-core (IPC / R-W Gate / SHM / Supervisor)"]
        PYPROV["vivarium-python (CPython Bundle Provisioner)"]
    end
    subgraph Guest["Python Process (Isolated)"]
        SDK["Generated SDK (Zero PyPI, Sync / asyncio)"]
    end
    Rust --> CORE
    CS & CPP & GO & TS --> FFI
    FFI --> CORE
    FFI --> PYPROV
    CORE <-->|"Named Pipe / UDS + SHM"| SDK
```

## 設計原則

1. **Out-of-Process IPC 専用**: `libpython` をホストプロセスに埋め込みません。`stdio` の多重化も行わず、Named Pipe (Windows) / Unix Domain Socket (Linux / macOS) のみを使用します。
2. **逆方向コールバックゼロ**: C ABI や各言語バインディングからネイティブ関数ポインタを受け取る設計を排除しました。Go の `NewCallback` や TypeScript の `koffi.register` は不要です。
3. **Schema-First (`.viv` IDL)**: `vivarium.toml` と `.viv` から正規化 JSON IR v2.0 を生成し、Python ゲストと 5 言語ホストの契約ズレを防ぎます。
4. **2 層双方向ゼロコピー共有メモリ**: `BlobRef` と DLPack 互換 `TensorRef` を双方から割り当て可能です。
