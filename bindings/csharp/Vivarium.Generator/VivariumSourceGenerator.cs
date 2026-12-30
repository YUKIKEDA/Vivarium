using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace Vivarium.Generator;

/// <summary>Roslyn incremental source generator translating <c>[VivariumContract]</c> classes into AOT-safe dispatchers.</summary>
[Generator(LanguageNames.CSharp)]
public sealed class VivariumSourceGenerator : IIncrementalGenerator
{
    /// <summary>Registers the incremental attribute pipeline for attribute-defined Vivarium contracts.</summary>
    /// <param name="context">Roslyn initialization context.</param>
    public void Initialize(IncrementalGeneratorInitializationContext context)
    {
        var contracts = context.SyntaxProvider.ForAttributeWithMetadataName(
            fullyQualifiedMetadataName: ContractExtractor.ContractAttr,
            predicate: static (node, _) => node is ClassDeclarationSyntax,
            transform: static (ctx, _) => (
                Symbol: ctx.TargetSymbol as INamedTypeSymbol,
                Syntax: ctx.TargetNode))
            .Where(static item => item.Symbol is not null);

        var combined = contracts.Combine(context.CompilationProvider);

        context.RegisterSourceOutput(combined, static (spc, pair) =>
        {
            var (item, compilation) = pair;
            var symbol = item.Symbol!;
            // Extract and validate per-contract metadata before emitting any source file.
            var extractor = new ContractExtractor(compilation);
            var (model, diagnostics) = extractor.Extract(symbol, item.Syntax);
            foreach (var diag in diagnostics)
            {
                spc.ReportDiagnostic(diag);
            }
            if (model is null)
            {
                return;
            }
            string hintName = string.IsNullOrEmpty(model.Namespace)
                ? $"{model.TypeName}.Vivarium.g.cs"
                : $"{model.Namespace}.{model.TypeName}.Vivarium.g.cs";
            spc.AddSource(hintName, ContractEmitter.Emit(model));
        });
    }
}
