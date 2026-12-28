if (-not ('WindowsPeDigest' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

public static class WindowsPeDigest
{
    [DllImport("wintrust.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool CryptCATAdminAcquireContext2(
        out IntPtr context, IntPtr subsystem, string algorithm, IntPtr policy, uint flags);

    [DllImport("wintrust.dll", SetLastError = true)]
    private static extern bool CryptCATAdminCalcHashFromFileHandle2(
        IntPtr context, SafeFileHandle file, ref uint hashSize, byte[] hash, uint flags);

    [DllImport("wintrust.dll")]
    private static extern bool CryptCATAdminReleaseContext(IntPtr context, uint flags);

    public static string GetHash(string path)
    {
        IntPtr context;
        if (!CryptCATAdminAcquireContext2(out context, IntPtr.Zero, "SHA256", IntPtr.Zero, 0))
            throw new Win32Exception(Marshal.GetLastWin32Error());
        try
        {
            using (var file = File.OpenRead(path))
            {
                uint size = 0;
                if (!CryptCATAdminCalcHashFromFileHandle2(context, file.SafeFileHandle, ref size, null, 0))
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                var hash = new byte[size];
                file.Position = 0;
                if (!CryptCATAdminCalcHashFromFileHandle2(context, file.SafeFileHandle, ref size, hash, 0))
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                return BitConverter.ToString(hash);
            }
        }
        finally
        {
            CryptCATAdminReleaseContext(context, 0);
        }
    }
}
'@
}

function Assert-SignedPeMatchesSource([string]$Source, [string]$Signed) {
    # The Windows PE SIP excludes Authenticode certificate data from the SHA-256 digest.
    $sourceHash = [WindowsPeDigest]::GetHash((Resolve-Path -LiteralPath $Source).ProviderPath)
    $signedHash = [WindowsPeDigest]::GetHash((Resolve-Path -LiteralPath $Signed).ProviderPath)
    if ($sourceHash -cne $signedHash) {
        throw "Signed binary does not match its source: $Source"
    }
}
