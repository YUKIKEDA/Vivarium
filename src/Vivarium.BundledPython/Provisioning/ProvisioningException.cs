namespace Vivarium.BundledPython.Provisioning;

internal sealed class ProvisioningException : Exception
{
    public ProvisioningException(string errorCode, string message, Exception? innerException = null)
        : base(message, innerException)
    {
        ErrorCode = errorCode;
    }

    public string ErrorCode { get; }
}
