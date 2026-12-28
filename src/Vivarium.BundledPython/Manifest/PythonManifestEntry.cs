namespace Vivarium.BundledPython.Manifest;

internal sealed record PythonManifestEntry(
    string Version,
    PythonDistributionKind Distribution,
    string Rid,
    string Url,
    string Sha256,
    PythonArchiveFormat Format,
    string FileName);
