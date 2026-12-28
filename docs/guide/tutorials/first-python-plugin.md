---
sidebar_position: 1
---

# 最初の Python プラグインを動かす

このチュートリアルでは、C# の CQRS コマンド／クエリ DTO に Vivarium の属性を付け、Roslyn Source Generator で自動生成されたルーターと Python SDK を使って、別プロセスの Python スクリプトから C# ホストを操作するまでを体験します。

## 前提条件

- **.NET 8.0 SDK 以上**
- **Python 3.11 以上**（Python SDK 自体は標準ライブラリのみで動作します）

## 全体の処理フロー

Vivarium は「ビルド時のコード生成」と「実行時のアウトオブプロセス IPC 通信」の 2 段階で動作します。各手順に入る前に全体像を確認してください。

```mermaid
sequenceDiagram
  participant Dev as ビルド時 (Vivarium.Generator)
  participant Host as .NET ホスト (VivariumHost)
  participant Bridge as CQRS Bridge (アプリ本体)
  participant Py as Python スクリプト

  Note over Dev,Py: 1. ビルド時: 属性付き DTO から静的ルーターとスキーマを生成
  Dev->>Host: VivariumGeneratedRouter をコード生成

  Note over Host,Py: 2. 起動時: Python SDK 出力と IPC リスナー開始
  Host->>Py: router.ExportPythonSdk("./python_sdk") で型付き SDK 出力
  Host->>Host: StartAsync() で Named Pipe / Unix Socket 待機 & セッション JSON 登録

  Note over Host,Py: 3. 実行時: 自動接続・認証・型安全な Command / Query 呼び出し
  Py->>Host: my_app.connect() (セッション自動検出 + rpc.handshake 認証)
  Host-->>Py: ハンドシェイク完了
  Py->>Host: app.scene.create_object(...) (JSON-RPC 2.0)
  Host->>Bridge: ExecuteCommandAsync<CreateObjectCommand, SceneObjectDto>(...)
  Bridge-->>Host: SceneObjectDto
  Host-->>Py: 型付き DTO (SceneObjectDto) に変換して返却
```

## 1. プロジェクト参照を追加する

ホストプロジェクト（`.csproj`）に `Vivarium.Abstractions`、`Vivarium.Runtime`、およびアナライザーとして `Vivarium.Generator` を参照します。

```xml
<ItemGroup>
  <ProjectReference Include="src/Vivarium.Abstractions/Vivarium.Abstractions.csproj" />
  <ProjectReference Include="src/Vivarium.Runtime/Vivarium.Runtime.csproj" />
  <ProjectReference Include="src/Vivarium.Generator/Vivarium.Generator.csproj"
                    OutputItemType="Analyzer"
                    ReferenceOutputAssembly="false" />
</ItemGroup>
```

## 2. コマンドとクエリ DTO に属性を付ける

既存の CQRS DTO に `[assembly: VivariumPackage(...)]`、`[VivariumCommand(...)]`、`[VivariumQuery(...)]` を付与します。XML ドキュメントコメント（`/// <summary>`）を書くと、生成される Python SDK の docstring にもそのまま反映されます。

```csharp
using Vivarium.Abstractions;

[assembly: VivariumPackage("my_app")]

namespace MyApp;

/// <summary>シーン内のエンティティを表します。</summary>
public sealed record SceneObjectDto(int ObjectId, string Name, double X, double Y);

/// <summary>新しいオブジェクトを作成します。</summary>
[VivariumCommand("scene.create_object", typeof(SceneObjectDto))]
public sealed record CreateObjectCommand(string Name, double X = 0.0, double Y = 0.0);

/// <summary>オブジェクトを相対移動します。</summary>
[VivariumCommand("scene.move_object")]
public sealed record MoveObjectCommand(int ObjectId, double Dx, double Dy);

/// <summary>シーン内の全オブジェクトを取得します。</summary>
[VivariumQuery("scene.get_objects", typeof(SceneObjectDto[]))]
public sealed record GetObjectsQuery;
```

プロジェクトをビルドすると、`Vivarium.Generator` が同じ名前空間に `VivariumGeneratedRouter` を自動生成します。

## 3. `IVivariumDispatcherBridge` を実装する

アプリの既存 CQRS ディスパッチャを `IVivariumDispatcherBridge` でラップします。Vivarium は DI コンテナを乗っ取らず、この 4 メソッド経由でのみアプリを呼び出します。

```csharp
using Vivarium.Abstractions;

namespace MyApp;

public sealed class MyAppBridge : IVivariumDispatcherBridge
{
    private readonly List<SceneObjectDto> _objects = [];
    private int _nextId = 1;

    public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct)
        where TCommand : notnull
    {
        if (command is MoveObjectCommand move)
        {
            int idx = _objects.FindIndex(o => o.ObjectId == move.ObjectId);
            if (idx < 0)
            {
                throw new VivariumValidationException($"Object {move.ObjectId} not found.");
            }

            SceneObjectDto cur = _objects[idx];
            _objects[idx] = cur with { X = cur.X + move.Dx, Y = cur.Y + move.Dy };
            return ValueTask.CompletedTask;
        }

        throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
    }

    public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct)
        where TCommand : notnull
    {
        if (command is CreateObjectCommand create)
        {
            var created = new SceneObjectDto(_nextId++, create.Name, create.X, create.Y);
            _objects.Add(created);
            return ValueTask.FromResult((TResult)(object)created);
        }

        throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
    }

    public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct)
        where TQuery : notnull
    {
        if (query is GetObjectsQuery)
        {
            return ValueTask.FromResult((TResult)(object)_objects.ToArray());
        }

        throw new VivariumMethodNotFoundException(typeof(TQuery).Name);
    }

    public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
        ValueTask.FromResult<IVivariumTransactionScope>(NoOpVivariumTransactionScope.Instance);
}
```

## 4. Python SDK を出力し、`VivariumHost` を起動する

`VivariumGeneratedRouter.Instance.ExportPythonSdk(...)` でゼロ依存 Python パッケージ（`__init__.py`、`__init__.pyi`、`types.py`、`types.pyi`、`py.typed`、およびランタイムコア一式）を出力し、`VivariumHost` を起動します。

```csharp
using Vivarium.Runtime;

var router = VivariumGeneratedRouter.Instance;
string sdkDir = router.ExportPythonSdk("./python_sdk");
Console.WriteLine($"Exported Python SDK to: {sdkDir}");

var bridge = new MyAppBridge();
await using var host = new VivariumHost(
    router,
    bridge,
    new VivariumHostOptions
    {
        WindowTitle = "ProjectA - MyApp",
    });

await host.StartAsync();
Console.WriteLine($"Listening on: {host.Endpoint}");
Console.ReadLine();
```

## 5. Python から接続して操作する

`PYTHONPATH` に `./python_sdk` を通して Python を実行すると、エンドポイント名や認証トークンを手入力せずに `connect()` 一発でホストへ接続できます。

```python
import my_app

with my_app.connect() as app:
    obj = app.scene.create_object(name="Impeller", x=1.0, y=2.0)
    app.scene.move_object(object_id=obj.object_id, dx=10.0, dy=-3.0)

    for item in app.scene.get_objects():
        print(item.object_id, item.name, item.x, item.y)
```

すべてのメソッド引数と戻り値には `.pyi` スタブと `py.typed` が付くため、VS Code（Pylance）や `ty` で完全な型補完・静的型チェックが効きます。

## 次のステップ

- トランザクション、プッシュイベント、共有メモリ配列をまとめて試す: [トランザクション・イベント・共有メモリを使う](transactions-events-and-tensors.md)
- デスクトップアプリでの Python 環境と SDK の配布設計: [デスクトップアプリでの Python 環境と SDK の配布設計](../how-to/distribute-python-env-and-sdk.md)
