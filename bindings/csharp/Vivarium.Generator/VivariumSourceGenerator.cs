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
            transform: static (ctx, _) =>
            {
                if (ctx.TargetSymbol is not INamedTypeSymbol symbol)
                {
                    return null;
                }
                // Extract purely value-equatable data inside transform so downstream steps
                // retain no ISymbol/SyntaxTree references and cache cleanly on unrelated edits.
                var extractor = new ContractExtractor();
                return extractor.Extract(symbol, ctx.TargetNode);
            })
            .Where(static result => result is not null)!;

        context.RegisterSourceOutput(contracts, static (spc, result) =>
        {
            foreach (var diag in result!.Diagnostics)
            {
                spc.ReportDiagnostic(diag.ToDiagnostic());
            }
            if (result.Model is null)
            {
                return;
            }
            string hintName = string.IsNullOrEmpty(result.Model.Namespace)
                ? $"{result.Model.TypeName}.Vivarium.g.cs"
                : $"{result.Model.Namespace}.{result.Model.TypeName}.Vivarium.g.cs";
            spc.AddSource(hintName, ContractEmitter.Emit(result.Model));
        });
    }
}
