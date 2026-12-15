# mp3_mf.ps1: Windows' own MP3 encoder and decoder, the oracle of the MP3 decoder (user/lib/audio/src/mp3.c), used by tests/host/mp3_reference_check.py.
# Nothing here belongs to this project: the encoder is Windows.Media.Transcoding (MediaEncodingProfile.CreateMp3, Media Foundation's MP3 encoder) and the
# decoder is Media Foundation's MP3 decoder behind a source reader. Windows 10 (1607) or later; no SDK, nothing downloaded.
#   powershell -File mp3_mf.ps1 -Encode -Wav in.wav -Out out.mp3 [-Bitrate 128000] [-Rate 44100] [-Channels 2]   (prints "encoded N bytes" or the reason)
#   powershell -File mp3_mf.ps1 -Decode -In file.mp3 -Out file.raw [-Float]       (prints "native ... decoded ..."; raw interleaved int16, or float32 with -Float)
#   powershell -File mp3_mf.ps1 -DecodeList list.txt [-Float]                     (each line "IN|OUT"; one result line per file)
#   powershell -File mp3_mf.ps1 -EncodeList list.txt                              (each line "WAV|OUT|BITRATE|RATE|CHANNELS"; one result line per file)
# The COM interfaces are declared by hand as in flac_mf_decode.ps1 (the whole vtable of IMFAttributes in every interface that derives from it).
param([switch]$Encode, [switch]$Decode, [string]$Wav, [string]$In, [string]$Out, [string]$DecodeList, [string]$EncodeList, [switch]$Float,
      [int]$Bitrate = 0, [int]$Rate = 0, [int]$Channels = 0, [string]$Quality = "High")
$ErrorActionPreference = "Stop"

if ($Encode -or $EncodeList) {
    Add-Type -AssemblyName System.Runtime.WindowsRuntime
    $null = [Windows.Media.Transcoding.MediaTranscoder, Windows.Media.Transcoding, ContentType = WindowsRuntime]
    $null = [Windows.Storage.StorageFile, Windows.Storage, ContentType = WindowsRuntime]
    $null = [Windows.Storage.StorageFolder, Windows.Storage, ContentType = WindowsRuntime]
    $null = [Windows.Media.MediaProperties.MediaEncodingProfile, Windows.Media.MediaProperties, ContentType = WindowsRuntime]
    $asTaskOp = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' })[0]
    $asTaskProg = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncActionWithProgress`1' })[0]
    function Await($op, $type) { $t = $asTaskOp.MakeGenericMethod($type).Invoke($null, @($op)); $t.Wait(-1) | Out-Null; return $t.Result }
    function EncodeOne($Wav, $Out, $Bitrate, $Rate, $Channels) {
    try {
        $src = Await ([Windows.Storage.StorageFile]::GetFileFromPathAsync($Wav)) ([Windows.Storage.StorageFile])
        $dir = Split-Path $Out
        $folder = Await ([Windows.Storage.StorageFolder]::GetFolderFromPathAsync($dir)) ([Windows.Storage.StorageFolder])
        $dst = Await ($folder.CreateFileAsync((Split-Path $Out -Leaf), [Windows.Storage.CreationCollisionOption]::ReplaceExisting)) ([Windows.Storage.StorageFile])
        $q = [Windows.Media.MediaProperties.AudioEncodingQuality]::$Quality
        $profile = [Windows.Media.MediaProperties.MediaEncodingProfile]::CreateMp3($q)
        if ($Rate) { $profile.Audio.SampleRate = $Rate }
        if ($Channels) { $profile.Audio.ChannelCount = $Channels }
        if ($Bitrate) { $profile.Audio.Bitrate = $Bitrate }
        $tc = New-Object Windows.Media.Transcoding.MediaTranscoder
        $prep = Await ($tc.PrepareFileTranscodeAsync($src, $dst, $profile)) ([Windows.Media.Transcoding.PrepareTranscodeResult])
        if (-not $prep.CanTranscode) { return "FAILED: cannot transcode: " + $prep.FailureReason }
        $action = $prep.TranscodeAsync()
        $t = $asTaskProg.MakeGenericMethod([double]).Invoke($null, @($action))
        $t.Wait(-1) | Out-Null
        return "encoded " + (Get-Item $Out).Length + " bytes " + $profile.Audio.SampleRate + "Hz " + $profile.Audio.ChannelCount + "ch " + $profile.Audio.Bitrate + "bps"
    } catch {
        return "FAILED: " + $_.Exception.Message
    }
    }
    if ($EncodeList) {
        foreach ($line in (Get-Content $EncodeList)) {
            if (-not $line.Trim()) { continue }
            $p = $line.Split('|')
            $p[1] + "|" + (EncodeOne $p[0] $p[1] ([int]$p[2]) ([int]$p[3]) ([int]$p[4]))
        }
        exit 0
    }
    $r = EncodeOne $Wav $Out $Bitrate $Rate $Channels
    $r
    if ($r -like "FAILED*") { exit 1 }
    exit 0
}

$code = @"
using System;
using System.IO;
using System.Runtime.InteropServices;

[ComImport, Guid("44ae0fa8-ea31-4109-8d2e-4cae4997c555"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IMFMediaType {
    void GetItem(); void GetItemType(); void CompareItem(); void Compare();
    void GetUINT32(ref Guid key, out uint value);
    void GetUINT64(); void GetDouble(); void GetGUID(); void GetStringLength(); void GetString(); void GetAllocatedString(); void GetBlobSize(); void GetBlob(); void GetAllocatedBlob(); void GetUnknown();
    void SetItem(); void DeleteItem(); void DeleteAllItems();
    void SetUINT32(ref Guid key, uint value);
    void SetUINT64(); void SetDouble();
    void SetGUID(ref Guid key, ref Guid value);
    void SetString(); void SetBlob(); void SetUnknown(); void LockStore(); void UnlockStore(); void GetCount(); void GetItemByIndex(); void CopyAllItems();
    void GetMajorType(); void IsCompressedFormat(); void IsEqual(); void GetRepresentation(); void FreeRepresentation();
}

[ComImport, Guid("045fa593-8799-42b8-bc8d-8968c6453507"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IMFMediaBuffer {
    void Lock(out IntPtr buffer, out int maxLength, out int currentLength);
    void Unlock();
    void GetCurrentLength(out int length);
    void SetCurrentLength(int length);
    void GetMaxLength(out int length);
}

[ComImport, Guid("c40a00f2-b93a-4d80-ae8c-5a1c634f58e4"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IMFSample {
    void GetItem(); void GetItemType(); void CompareItem(); void Compare();
    void GetUINT32(ref Guid key, out uint value);
    void GetUINT64(); void GetDouble(); void GetGUID(); void GetStringLength(); void GetString(); void GetAllocatedString(); void GetBlobSize(); void GetBlob(); void GetAllocatedBlob(); void GetUnknown();
    void SetItem(); void DeleteItem(); void DeleteAllItems();
    void SetUINT32(ref Guid key, uint value);
    void SetUINT64(); void SetDouble();
    void SetGUID(ref Guid key, ref Guid value);
    void SetString(); void SetBlob(); void SetUnknown(); void LockStore(); void UnlockStore(); void GetCount(); void GetItemByIndex(); void CopyAllItems();
    void GetSampleFlags(); void SetSampleFlags(); void GetSampleTime(); void SetSampleTime(); void GetSampleDuration(); void SetSampleDuration(); void GetBufferCount(); void GetBufferByIndex();
    void ConvertToContiguousBuffer(out IMFMediaBuffer buffer);
}

[ComImport, Guid("70ae66f2-c809-4e4f-8915-bdcb406b7993"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IMFSourceReader {
    void GetStreamSelection(uint index, out bool selected);
    void SetStreamSelection(uint index, bool selected);
    void GetNativeMediaType(uint stream, uint index, out IMFMediaType type);
    void GetCurrentMediaType(uint stream, out IMFMediaType type);
    void SetCurrentMediaType(uint stream, IntPtr reserved, IMFMediaType type);
    void SetCurrentPosition();
    void ReadSample(uint stream, uint flags, out uint actualStream, out uint streamFlags, out long timestamp, out IMFSample sample);
    void Flush(uint stream);
}

public static class MF {
    [DllImport("mfplat.dll")] static extern int MFStartup(uint version, uint flags);
    [DllImport("mfplat.dll")] static extern int MFCreateMediaType(out IMFMediaType type);
    [DllImport("mfreadwrite.dll", CharSet = CharSet.Unicode)] static extern int MFCreateSourceReaderFromURL(string url, IntPtr attrs, out IMFSourceReader reader);

    static Guid MAJOR = new Guid("48eba18e-f8c9-4687-bf11-0a74c9f96a8f");
    static Guid SUBTYPE = new Guid("f7e34c9a-42e8-4714-b74b-cb29d72c35e5");
    static Guid AUDIO = new Guid("73647561-0000-0010-8000-00AA00389B71");
    static Guid PCM = new Guid("00000001-0000-0010-8000-00AA00389B71");
    static Guid FLOAT = new Guid("00000003-0000-0010-8000-00AA00389B71");
    static Guid CHANNELS = new Guid("37e48bf5-645e-4c5b-89de-ada9e29b696a");
    static Guid RATE = new Guid("5faeeae7-0290-4c31-9e8a-c534f68d9dba");
    static Guid BITS = new Guid("f2deb57f-40fa-4764-aa33-ed4f2d1ff669");
    static bool started = false;

    static uint U32(IMFMediaType t, Guid key) { uint v; try { t.GetUINT32(ref key, out v); } catch (Exception) { v = 0xFFFFFFFF; } return v; }
    static void Check(int hr, string what) { if (hr < 0) throw new Exception(what + " failed: 0x" + hr.ToString("X8")); }

    public static string Decode(string input, string output, bool asFloat) {
        string step = "start";
        try {
            if (!started) { step = "MFStartup"; Check(MFStartup(0x00020070, 0), "MFStartup"); started = true; }
            IMFSourceReader reader;
            step = "create reader"; Check(MFCreateSourceReaderFromURL(input, IntPtr.Zero, out reader), "MFCreateSourceReaderFromURL");
            IMFMediaType native;
            step = "native type"; reader.GetNativeMediaType(0xFFFFFFFD, 0, out native);
            uint nch = U32(native, CHANNELS), nrate = U32(native, RATE);
            IMFMediaType want;
            step = "create type"; Check(MFCreateMediaType(out want), "MFCreateMediaType");
            step = "set major"; want.SetGUID(ref MAJOR, ref AUDIO);
            Guid sub = asFloat ? FLOAT : PCM;
            step = "set subtype"; want.SetGUID(ref SUBTYPE, ref sub);
            step = "set bits"; want.SetUINT32(ref BITS, asFloat ? 32u : 16u);
            step = "SetCurrentMediaType"; reader.SetCurrentMediaType(0xFFFFFFFD, IntPtr.Zero, want);
            IMFMediaType cur;
            step = "GetCurrentMediaType"; reader.GetCurrentMediaType(0xFFFFFFFD, out cur);
            uint ch = U32(cur, CHANNELS), rate = U32(cur, RATE), bits = U32(cur, BITS);
            long total = 0, first = -1;
            using (var f = new FileStream(output, FileMode.Create)) {
                for (;;) {
                    uint stream, flags; long ts; IMFSample sample;
                    step = "ReadSample"; reader.ReadSample(0xFFFFFFFD, 0, out stream, out flags, out ts, out sample);
                    if ((flags & 2) != 0) break;
                    if (sample == null) continue;
                    if (first < 0) first = ts;
                    IMFMediaBuffer buf;
                    step = "contiguous"; sample.ConvertToContiguousBuffer(out buf);
                    IntPtr p; int max, len;
                    step = "lock"; buf.Lock(out p, out max, out len);
                    byte[] bytes = new byte[len];
                    Marshal.Copy(p, bytes, 0, len);
                    buf.Unlock();
                    f.Write(bytes, 0, len);
                    total += len;
                    Marshal.ReleaseComObject(buf);
                    Marshal.ReleaseComObject(sample);
                }
            }
            Marshal.ReleaseComObject(reader);
            return "native " + nch + "ch " + nrate + "Hz; decoded " + ch + "ch " + rate + "Hz " + bits + "bit " + total + " bytes first_ts " + first;
        } catch (Exception e) {
            return "FAILED at step '" + step + "': " + e.Message;
        }
    }
}
"@
Add-Type -TypeDefinition $code -Language CSharp
if ($DecodeList) {
    foreach ($line in (Get-Content $DecodeList)) {
        if (-not $line.Trim()) { continue }
        $parts = $line.Split('|')
        $parts[0] + "|" + [MF]::Decode($parts[0], $parts[1], [bool]$Float)
    }
} else {
    [MF]::Decode($In, $Out, [bool]$Float)
}
