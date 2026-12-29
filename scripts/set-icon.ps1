param(
    [Parameter(Mandatory=$true)][string]$Exe,
    [Parameter(Mandatory=$true)][string]$Ico
)

# Embeds a multi-size Windows .ico as RT_GROUP_ICON #1 (and RT_ICON #1..N)
# into a PE executable using Win32 BeginUpdateResourceW/UpdateResourceW.
$ErrorActionPreference = 'Stop'

$exePath = [System.IO.Path]::GetFullPath($Exe)
$icoPath = [System.IO.Path]::GetFullPath($Ico)
if (-not (Test-Path $exePath)) { throw "EXE not found: $exePath" }
if (-not (Test-Path $icoPath)) { throw "ICO not found: $icoPath" }

$code = @"
using System;
using System.IO;
using System.Runtime.InteropServices;

public static class PeIconUpdater {
    const uint RT_ICON = 3;
    const uint RT_GROUP_ICON = 14;
    const ushort LANG_NEUTRAL = 0;

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr BeginUpdateResourceW(string pFileName, bool bDeleteExistingResources);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool UpdateResourceW(IntPtr hUpdate, IntPtr lpType, IntPtr lpName, ushort wLanguage, byte[] lpData, uint cbData);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool EndUpdateResourceW(IntPtr hUpdate, bool fDiscard);

    public static int Apply(string exePath, string icoPath) {
        byte[] ico = File.ReadAllBytes(icoPath);
        if (ico.Length < 6) throw new Exception("ICO too small");
        ushort reserved = BitConverter.ToUInt16(ico, 0);
        ushort type = BitConverter.ToUInt16(ico, 2);
        ushort count = BitConverter.ToUInt16(ico, 4);
        if (reserved != 0 || type != 1 || count == 0) throw new Exception("Invalid ICO header");

        IntPtr h = BeginUpdateResourceW(exePath, false);
        if (h == IntPtr.Zero) throw new Exception("BeginUpdateResourceW failed: " + Marshal.GetLastWin32Error());

        bool ok = false;
        try {
            byte[] grp = new byte[6 + 14 * count];
            Buffer.BlockCopy(ico, 0, grp, 0, 6);

            for (int i = 0; i < count; i++) {
                int srcOff = 6 + i * 16;
                int dstOff = 6 + i * 14;
                // Copy bWidth, bHeight, bColorCount, bReserved, wPlanes, wBitCount, dwBytesInRes
                Buffer.BlockCopy(ico, srcOff, grp, dstOff, 12);
                uint bytesInRes = BitConverter.ToUInt32(ico, srcOff + 8);
                uint imageOffset = BitConverter.ToUInt32(ico, srcOff + 12);
                ushort iconId = (ushort)(i + 1);
                grp[dstOff + 12] = (byte)(iconId & 0xFF);
                grp[dstOff + 13] = (byte)((iconId >> 8) & 0xFF);

                byte[] img = new byte[bytesInRes];
                Buffer.BlockCopy(ico, (int)imageOffset, img, 0, (int)bytesInRes);
                if (!UpdateResourceW(h, (IntPtr)RT_ICON, (IntPtr)iconId, LANG_NEUTRAL, img, bytesInRes)) {
                    throw new Exception("UpdateResourceW(RT_ICON) failed: " + Marshal.GetLastWin32Error());
                }
            }

            if (!UpdateResourceW(h, (IntPtr)RT_GROUP_ICON, (IntPtr)1, LANG_NEUTRAL, grp, (uint)grp.Length)) {
                throw new Exception("UpdateResourceW(RT_GROUP_ICON) failed: " + Marshal.GetLastWin32Error());
            }
            ok = true;
            return count;
        } finally {
            if (!EndUpdateResourceW(h, !ok) && ok) {
                throw new Exception("EndUpdateResourceW failed: " + Marshal.GetLastWin32Error());
            }
        }
    }
}
"@

Add-Type -TypeDefinition $code -Language CSharp
$n = [PeIconUpdater]::Apply($exePath, $icoPath)
Write-Output ("icon embedded: {0} sizes from {1}" -f $n, $Ico)
