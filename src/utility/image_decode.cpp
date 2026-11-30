//
// Copyright 2024-2025 Andon "Kaldaien" Coleman
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to
// deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
// sell copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
// DEALINGS IN THE SOFTWARE.
//

// Decoding images: what used to be LoadLibraryTexture in tabs/viewer.cpp, see utility/image_decode.h

#include <utility/image_decode.h>

#include <filesystem>
#include <SKIV.h>
#include <utility/utility.h>
#include <utility/skif_imgui.h>
#include <utility/fsutil.h>
#include <utility/registry.h>
#include <utility/sk_utility.h>

#include "DirectXTex/DirectXTex.h"
#include <wincodec.h>
#include <dxgi1_4.h> // IDXGIAdapter3::QueryVideoMemoryInfo (animated images)

#ifdef OpenEXR
#ifdef _M_X64
#include <package_misc/DirectXTexEXR.h>
#endif
#endif

#include <string>
#include <fstream>
#include <concurrent_queue.h>

#define SKIV_DEFAULT_GENERAL_PURPOSE_DECODER ImageDecoder_WIC
//#define SKIV_DEFAULT_GENERAL_PURPOSE_DECODER ImageDecoder_stbi
#define STB_IMAGE_IMPLEMENTATION
#define STBI_WINDOWS_UTF8
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_TGA
#define STBI_ONLY_BMP
#define STBI_ONLY_PSD
#define STBI_ONLY_GIF
#define STBI_ONLY_HDR
//#define STBI_ONLY_PIC
//#define STBI_ONLY_PNM

#ifdef _M_X64
#include <jxl/codestream_header.h>
#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <jxl/resizable_parallel_runner.h>
#include <jxl/resizable_parallel_runner_cxx.h>
#include <jxl/types.h>
#endif

#include <stb_image.h>

// Animated images (APNG, GIF, WebP; AVIF: further below), and WebP still images: libwebp, and the decoders ported from SKIF. They use
//   stb_image's internals, so they are included here, where stb_image is implemented.
#include <functional>
#include <libwebp/src/webp/decode.h>
#include <libwebp/src/webp/demux.h>
#include "../utility/animated_images.inl"
#include "../utility/color_source.inl"

// Color conversion of images that are not sRGB (wide gamut): Little CMS (packages_misc\lcms2)
#include <thread>
#include <atomic>
#define CMS_NO_REGISTER_KEYWORD 1 // C++17 has no register keyword
#include <lcms2/include/lcms2.h>
#include "../utility/color_convert.inl"
#include "../utility/psd.inl"
#include "../utility/jpeg_preview.inl"

#include <utility/image.h>

thread_local stbi__context::iccp_s SKIV_STBI_ICCP;
thread_local bool                  SKIV_STBI_srgb;
thread_local stbi__context::cicp_s SKIV_STBI_CICP;
thread_local stbi__context::sbit_s SKIV_STBI_SBIT;
thread_local stbi__result_info     SKIV_STBI_ResultInfo;
thread_local bool                  SKIV_STBI_RawCMYK = false; // JPEGs: CMYK and YCCK as they are (see _LoadProgressiveJPEG)

// Identify file type by reading the file signature
const std::initializer_list<FileSignature> supported_formats =
{
  FileSignature { L"image/jpeg",                { L".jpg", L".jpeg" },  { 0xFF, 0xD8, 0x00, 0x00 },   // JPEG (SOI; Start of Image)
                                                                        { 0xFF, 0xFF, 0x00, 0x00 } }, // JPEG App Markers are masked as they can be all over the place (e.g. 0xFF 0xD8 0xFF 0xED)
  FileSignature { L"image/png",                 { L".png"  },           { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A } },
  FileSignature { L"image/webp",                { L".webp" },           { 0x52, 0x49, 0x46, 0x46, 0x00, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50 },   // 52 49 46 46 ?? ?? ?? ?? 57 45 42 50
                                                                        { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF } }, // mask
  FileSignature { L"image/bmp",                 { L".bmp"  },           { 0x42, 0x4D } },
  FileSignature { L"image/vnd.ms-photo",        { L".jxr", L".hdp"  },  { 0x49, 0x49, 0xBC } },
  FileSignature { L"image/vnd.adobe.photoshop", { L".psd", L".psb", L".pdd" }, { 0x38, 0x42, 0x50, 0x53 } },
  FileSignature { L"image/tiff",                { L".tiff", L".tif" },  { 0x49, 0x49, 0x2A, 0x00 } }, // TIFF: little-endian
  FileSignature { L"image/tiff",                { L".tiff", L".tif" },  { 0x4D, 0x4D, 0x00, 0x2A } }, // TIFF: big-endian
  FileSignature { L"image/gif",                 { L".gif"  },           { 0x47, 0x49, 0x46, 0x38, 0x37, 0x61 } }, // GIF87a
  FileSignature { L"image/gif",                 { L".gif"  },           { 0x47, 0x49, 0x46, 0x38, 0x39, 0x61 } }, // GIF89a
  FileSignature { L"image/vnd.radiance",        { L".hdr"  },           { 0x23, 0x3F, 0x52, 0x41, 0x44, 0x49, 0x41, 0x4E, 0x43, 0x45, 0x0A } }, // Radiance High Dynamic Range image file
#ifdef _M_X64
  FileSignature { L"image/x-exr",               { L".exr"  },           { 0x76, 0x2F, 0x31, 0x01 } },
#endif
  FileSignature { L"image/heic",                { L".heic" },           { 0x00, 0x00, 0x00, 0x20, 0x66, 0x74, 0x79, 0x70, 0x68, 0x65, 0x69, 0x63 },   // ftypheic
                                                                        { 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } }, // ?? ?? ?? ?? 66 74 79 70 68 65 69 63
  FileSignature { L"image/avif",                { L".avif" },           { 0x00, 0x00, 0x00, 0x20, 0x66, 0x74, 0x79, 0x70, 0x61, 0x76, 0x69, 0x66 },   // ftypavif
                                                                        { 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } }, // ?? ?? ?? ?? 66 74 79 70 61 76 69 66
  FileSignature { L"image/avif",                { L".avif", L".avifs" }, { 0x00, 0x00, 0x00, 0x20, 0x66, 0x74, 0x79, 0x70, 0x61, 0x76, 0x69, 0x73 },  // ftypavis: image sequences (animated)
                                                                        { 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } }, // ?? ?? ?? ?? 66 74 79 70 61 76 69 73
  FileSignature { L"image/jxl",                 { L".jxl"  },           { 0xFF, 0x0A } },                                                             // Naked
  FileSignature { L"image/jxl",                 { L".jxl"  },           { 0x00, 0x00, 0x00, 0x0C, 0x4A, 0x58, 0x4C, 0x20, 0x0D, 0x0A, 0x87, 0x0A } }, // ISOBMFF-based container
  FileSignature { L"image/vnd-ms.dds",          { L".dds"  },           { 0x44, 0x44, 0x53, 0x20 } },
//FileSignature { L"image/x-targa",             { L".tga"  },           { 0x00, } }, // TGA has no real unique header identifier, so just use the file extension on those
};

bool isJXLDecoderAvailable (void)
{
  static HMODULE hModBrotliCommon = nullptr;
  static HMODULE hModBrotliDec    = nullptr;
  static HMODULE hModBrotliEnc    = nullptr;
  static HMODULE hModJXL          = nullptr;
  static HMODULE hModJXLCMS       = nullptr;
  static HMODULE hModJXLThreads   = nullptr;

  static const wchar_t* wszPluginArch =
    SK_RunLHIfBitness ( 64, LR"(x64\)",
                            LR"(x86\)" );

  // Once, by whichever thread asks first; any other thread asking meanwhile waits for it, rather than finding libjxl not
  //   loaded yet (and taking JPEG XL for unsupported)
  static std::once_flag loaded;

  std::call_once (loaded, [](void)
  {
    SKIF_RegistrySettings& _registry =
      SKIF_RegistrySettings::GetInstance ();

    std::wstring path_to_sk =
      _registry.regKVPathSpecialK.getData ();

    std::error_code                            ec;
    if (! std::filesystem::exists (path_to_sk, ec))
    {
      path_to_sk =
        SKIF_CommonPathsCache::GetInstance ().my_documents.path;

      path_to_sk += LR"(\My Mods\SpecialK\)";
    }

    if (std::filesystem::exists (path_to_sk, ec))
    {
      path_to_sk += LR"(\PlugIns\ThirdParty\Image Codecs\libjxl\)";
      path_to_sk += wszPluginArch;

      std::filesystem::create_directories
                                  (path_to_sk, ec);
      if (std::filesystem::exists (path_to_sk, ec))
      {
        std::wstring path_to_brotlicommon = path_to_sk + L"brotlicommon.dll";
        std::wstring path_to_brotlienc    = path_to_sk + L"brotlienc.dll";
        std::wstring path_to_brotlidec    = path_to_sk + L"brotlidec.dll";
        std::wstring path_to_jxl_threads  = path_to_sk + L"jxl_threads.dll";
        std::wstring path_to_jxl_cms      = path_to_sk + L"jxl_cms.dll";
        std::wstring path_to_jxl          = path_to_sk + L"jxl.dll";

        if (! std::filesystem::exists (path_to_brotlicommon, ec))
          SKIF_Util_GetWebResource (L"https://sk-data.special-k.info/addon/ImageCodecs/libjxl/x64/brotlicommon.dll", path_to_brotlicommon);

        if (! std::filesystem::exists (path_to_brotlienc, ec))
          SKIF_Util_GetWebResource (L"https://sk-data.special-k.info/addon/ImageCodecs/libjxl/x64/brotlienc.dll",    path_to_brotlienc);

        if (! std::filesystem::exists (path_to_brotlidec, ec))
          SKIF_Util_GetWebResource (L"https://sk-data.special-k.info/addon/ImageCodecs/libjxl/x64/brotlidec.dll",    path_to_brotlidec);

        if (! std::filesystem::exists (path_to_jxl, ec))
          SKIF_Util_GetWebResource (L"https://sk-data.special-k.info/addon/ImageCodecs/libjxl/x64/jxl.dll",          path_to_jxl);

        if (! std::filesystem::exists (path_to_jxl_cms, ec))
          SKIF_Util_GetWebResource (L"https://sk-data.special-k.info/addon/ImageCodecs/libjxl/x64/jxl_cms.dll",      path_to_jxl_cms);

        if (! std::filesystem::exists (path_to_jxl_threads, ec))
          SKIF_Util_GetWebResource (L"https://sk-data.special-k.info/addon/ImageCodecs/libjxl/x64/jxl_threads.dll",  path_to_jxl_threads);

        // JXL depends on CMS to be loaded first

        hModBrotliCommon = LoadLibraryW (path_to_brotlicommon.c_str ());
        hModBrotliDec    = LoadLibraryW (path_to_brotlidec.   c_str ());
        hModBrotliEnc    = LoadLibraryW (path_to_brotlienc.   c_str ());
        hModJXLThreads   = LoadLibraryW (path_to_jxl_threads. c_str ());
        hModJXLCMS       = LoadLibraryW (path_to_jxl_cms.     c_str ());
        hModJXL          = LoadLibraryW (path_to_jxl.         c_str ());

        if ( hModBrotliCommon != nullptr &&
             hModBrotliDec    != nullptr &&
             hModBrotliEnc    != nullptr &&
             hModJXL          != nullptr &&
             hModJXLCMS       != nullptr &&
             hModJXLThreads   != nullptr )
        {
          PLOG_INFO << "Loaded JPEG XL DLLs from: " << path_to_sk;
          return;
        }
      }
    }

    if (hModBrotliCommon == nullptr) hModBrotliCommon = LoadLibraryW (L"brotlicommon.dll");
    if (hModBrotliDec    == nullptr) hModBrotliDec    = LoadLibraryW (L"brotlidec.dll");
    if (hModBrotliEnc    == nullptr) hModBrotliEnc    = LoadLibraryW (L"brotlienc.dll");
    if (hModJXLThreads   == nullptr) hModJXLThreads   = LoadLibraryW (L"jxl_threads.dll");
    if (hModJXLCMS       == nullptr) hModJXLCMS       = LoadLibraryW (L"jxl_cms.dll");
    if (hModJXL          == nullptr) hModJXL          = LoadLibraryW (L"jxl.dll");

    if ( hModBrotliCommon != nullptr &&
         hModBrotliDec    != nullptr &&
         hModBrotliEnc    != nullptr &&
         hModJXL          != nullptr &&
         hModJXLCMS       != nullptr &&
         hModJXLThreads   != nullptr )
    {
      PLOG_INFO << "Loaded JPEG XL DLLs from default DLL search path";
      return;
    }
  });

  const bool supported =
    ( hModBrotliCommon != nullptr &&
      hModBrotliDec    != nullptr &&
      hModBrotliEnc    != nullptr &&
      hModJXL          != nullptr &&
      hModJXLThreads   != nullptr &&
      hModJXLCMS       != nullptr );

  if (! supported)
  {
    ImGuiToast toast = {
      ImGuiToastType::Warning, 3333,
        "JPEG XL Unsupported because Special K is not Installed",
        "Please install Special K and run SKIV again to view JPEG XL images.\r\n\t"
        "> You may also manually place (64-bit versions of) jxl.dll, jxl_cms.dll and jxl_threads.dll in SKIV's directory."
    };
  }

  return supported;
}

bool isExtensionSupported (const std::wstring extension)
{
  for (auto& type : supported_formats)
  {
    if (SKIF_Util_HasFileExtension (extension, type))
    {
#ifdef _M_X64
      // Support for JXL is optional
      if (type.mime_type == L"image/jxl")
      {
        return isJXLDecoderAvailable ();
      }
#endif

      return true;
    }
  }

  return false;
}

#pragma region LoadTexture

extern CComPtr <ID3D11Device> SKIF_D3D11_GetDevice (bool bWait = true);

enum ImageDecoder {
  ImageDecoder_None,
  ImageDecoder_WIC,
  ImageDecoder_DDS,
  ImageDecoder_stbi,
  ImageDecoder_JXL,
#ifdef _M_X64
  ImageDecoder_EXR,
#endif
  ImageDecoder_HDR,
  ImageDecoder_UHDR,
  ImageDecoder_AVIF,
  ImageDecoder_WebP,
  ImageDecoder_PSD   // SKIV's own (psd.inl): WIC has no PSD codec
};

class SK_AutoFile {
public:
  SK_AutoFile (FILE* pFile) : file_ (pFile)
  {
    if (file_ != nullptr)
    {
      auto orig_pos = ftell (pFile);
                      fseek (pFile,        0, SEEK_END);
              size_ = ftell (pFile);
                      fseek (pFile, orig_pos, SEEK_SET);
    }
  }

  ~SK_AutoFile (void)
  {
    if (file_ != nullptr)
    {
      fclose (std::exchange (file_, nullptr));
    }
  }

  size_t getInitialSize (void) const {
    return size_;
  }

private:
  size_t size_;
  FILE*  file_;
};

const char*
SKIV_DXGI_FormatName (DXGI_FORMAT format)
{
#define _FMT(name) case DXGI_FORMAT_##name: return #name;
  switch (format)
  {
    _FMT(UNKNOWN)
    _FMT(R32G32B32A32_TYPELESS) _FMT(R32G32B32A32_FLOAT) _FMT(R32G32B32A32_UINT) _FMT(R32G32B32A32_SINT)
    _FMT(R32G32B32_TYPELESS)    _FMT(R32G32B32_FLOAT)    _FMT(R32G32B32_UINT)    _FMT(R32G32B32_SINT)
    _FMT(R16G16B16A16_TYPELESS) _FMT(R16G16B16A16_FLOAT) _FMT(R16G16B16A16_UNORM) _FMT(R16G16B16A16_UINT)
    _FMT(R16G16B16A16_SNORM)    _FMT(R16G16B16A16_SINT)
    _FMT(R32G32_TYPELESS)       _FMT(R32G32_FLOAT)       _FMT(R32G32_UINT)       _FMT(R32G32_SINT)
    _FMT(R32G8X24_TYPELESS)     _FMT(D32_FLOAT_S8X24_UINT) _FMT(R32_FLOAT_X8X24_TYPELESS) _FMT(X32_TYPELESS_G8X24_UINT)
    _FMT(R10G10B10A2_TYPELESS)  _FMT(R10G10B10A2_UNORM)  _FMT(R10G10B10A2_UINT)  _FMT(R11G11B10_FLOAT)
    _FMT(R8G8B8A8_TYPELESS)     _FMT(R8G8B8A8_UNORM)     _FMT(R8G8B8A8_UNORM_SRGB) _FMT(R8G8B8A8_UINT)
    _FMT(R8G8B8A8_SNORM)        _FMT(R8G8B8A8_SINT)
    _FMT(R16G16_TYPELESS)       _FMT(R16G16_FLOAT)       _FMT(R16G16_UNORM)      _FMT(R16G16_UINT)
    _FMT(R16G16_SNORM)          _FMT(R16G16_SINT)
    _FMT(R32_TYPELESS)          _FMT(D32_FLOAT)          _FMT(R32_FLOAT)         _FMT(R32_UINT)          _FMT(R32_SINT)
    _FMT(R24G8_TYPELESS)        _FMT(D24_UNORM_S8_UINT)  _FMT(R24_UNORM_X8_TYPELESS) _FMT(X24_TYPELESS_G8_UINT)
    _FMT(R8G8_TYPELESS)         _FMT(R8G8_UNORM)         _FMT(R8G8_UINT)         _FMT(R8G8_SNORM)        _FMT(R8G8_SINT)
    _FMT(R16_TYPELESS)          _FMT(R16_FLOAT)          _FMT(D16_UNORM)         _FMT(R16_UNORM)         _FMT(R16_UINT)
    _FMT(R16_SNORM)             _FMT(R16_SINT)
    _FMT(R8_TYPELESS)           _FMT(R8_UNORM)           _FMT(R8_UINT)           _FMT(R8_SNORM)          _FMT(R8_SINT)
    _FMT(A8_UNORM)              _FMT(R1_UNORM)           _FMT(R9G9B9E5_SHAREDEXP)
    _FMT(R8G8_B8G8_UNORM)       _FMT(G8R8_G8B8_UNORM)
    _FMT(BC1_TYPELESS)          _FMT(BC1_UNORM)          _FMT(BC1_UNORM_SRGB)
    _FMT(BC2_TYPELESS)          _FMT(BC2_UNORM)          _FMT(BC2_UNORM_SRGB)
    _FMT(BC3_TYPELESS)          _FMT(BC3_UNORM)          _FMT(BC3_UNORM_SRGB)
    _FMT(BC4_TYPELESS)          _FMT(BC4_UNORM)          _FMT(BC4_SNORM)
    _FMT(BC5_TYPELESS)          _FMT(BC5_UNORM)          _FMT(BC5_SNORM)
    _FMT(B5G6R5_UNORM)          _FMT(B5G5R5A1_UNORM)     _FMT(B8G8R8A8_UNORM)    _FMT(B8G8R8X8_UNORM)
    _FMT(R10G10B10_XR_BIAS_A2_UNORM)
    _FMT(B8G8R8A8_TYPELESS)     _FMT(B8G8R8A8_UNORM_SRGB) _FMT(B8G8R8X8_TYPELESS) _FMT(B8G8R8X8_UNORM_SRGB)
    _FMT(BC6H_TYPELESS)         _FMT(BC6H_UF16)          _FMT(BC6H_SF16)
    _FMT(BC7_TYPELESS)          _FMT(BC7_UNORM)          _FMT(BC7_UNORM_SRGB)
    _FMT(AYUV) _FMT(Y410) _FMT(Y416) _FMT(NV12) _FMT(P010) _FMT(P016) _FMT(420_OPAQUE) _FMT(YUY2) _FMT(Y210) _FMT(Y216)
    _FMT(NV11) _FMT(AI44) _FMT(IA44) _FMT(P8) _FMT(A8P8)
    _FMT(B4G4R4A4_UNORM)
    _FMT(P208) _FMT(V208) _FMT(V408)
    default: break;
  }
#undef _FMT

  // Not of the SDK's enum (Xbox, or newer ones such as A4B4G4R4_UNORM = 191)
  if (static_cast <int> (format) == 191)
    return "A4B4G4R4_UNORM";

  return "UNKNOWN";
}

int
SKIV_DXGI_NumberOfChannels (DXGI_FORMAT format)
{
  switch (format)
  {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
      return 4;

    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      return 3;

    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
      return 2;

    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R1_UNORM:
      return 1;

    case DXGI_FORMAT_R8G8_B8G8_UNORM:
    case DXGI_FORMAT_G8R8_G8B8_UNORM:
      return -1; // ?

    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
      return 4;

    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
      return 1;

    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
      return 2;

    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
      return 3;

    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
      return 4;

    case DXGI_FORMAT_AYUV:
    case DXGI_FORMAT_Y410:
    case DXGI_FORMAT_Y416:
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_420_OPAQUE:
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216:
    case DXGI_FORMAT_NV11:
    case DXGI_FORMAT_AI44:
    case DXGI_FORMAT_IA44:
    case DXGI_FORMAT_P8:
    case DXGI_FORMAT_A8P8:
      return -1; // ?

    case DXGI_FORMAT_P208:
    case DXGI_FORMAT_V208:
    case DXGI_FORMAT_V408:
      return -1; // ?

    default:
      return 0;
  }
}

// The frames of an animated image are decoded as it plays (_StreamAnimation). All of them are kept once decoded if
//   together they take no more than s_animKeepBudget of video memory (and half of what Windows says is left for SKIV);
//     otherwise they are streamed: a window of a few frames around the one shown is kept, of up to s_animStreamBudget
//       (and from s_animMinWindow to s_animMaxWindow frames), and the file is decoded again each time it loops.
#ifdef _WIN64
static constexpr double   s_animKeepBudget   = 512.0 * 1024 * 1024;
static constexpr double   s_animStreamBudget = 256.0 * 1024 * 1024;
#else
static constexpr double   s_animKeepBudget   = 128.0 * 1024 * 1024;
static constexpr double   s_animStreamBudget =  64.0 * 1024 * 1024;
#endif
static constexpr uint32_t s_animMaxFrames    = 10000;
static constexpr size_t   s_animMinWindow    = 4;
static constexpr size_t   s_animMaxWindow    = 24;

#ifdef _M_X64
#pragma region JPEG XL

// libjxl's functions (jxl.dll and jxl_threads.dll, which isJXLDecoderAvailable loads), looked up once they can be: used by
//   the still image decoder (_DecodeImage) and the animated one (_DecodeJXL), on any thread
struct jxl_api_s
{
  bool available = false;

  decltype (&JxlDecoderCreate)                   DecoderCreate                   = nullptr;
  decltype (&JxlDecoderDestroy)                  DecoderDestroy                  = nullptr;
  decltype (&JxlDecoderSubscribeEvents)          DecoderSubscribeEvents          = nullptr;
  decltype (&JxlDecoderSetInput)                 DecoderSetInput                 = nullptr;
  decltype (&JxlDecoderCloseInput)               DecoderCloseInput               = nullptr;
  decltype (&JxlDecoderProcessInput)             DecoderProcessInput             = nullptr;
  decltype (&JxlDecoderGetBasicInfo)             DecoderGetBasicInfo             = nullptr;
  decltype (&JxlDecoderGetFrameHeader)           DecoderGetFrameHeader           = nullptr;
  decltype (&JxlDecoderImageOutBufferSize)       DecoderImageOutBufferSize       = nullptr;
  decltype (&JxlDecoderSetImageOutBuffer)        DecoderSetImageOutBuffer        = nullptr;
  decltype (&JxlDecoderSetParallelRunner)        DecoderSetParallelRunner        = nullptr;
  decltype (&JxlDecoderSetPreferredColorProfile) DecoderSetPreferredColorProfile = nullptr;
  decltype (&JxlDecoderGetColorAsEncodedProfile) DecoderGetColorAsEncodedProfile = nullptr;
  decltype (&JxlDecoderGetICCProfileSize)        DecoderGetICCProfileSize        = nullptr; // (Optional)
  decltype (&JxlDecoderGetColorAsICCProfile)     DecoderGetColorAsICCProfile     = nullptr; // (Optional)

  decltype (&JxlResizableParallelRunnerCreate)         RunnerCreate         = nullptr;
  decltype (&JxlResizableParallelRunnerSuggestThreads) RunnerSuggestThreads = nullptr;
  decltype (&JxlResizableParallelRunnerSetThreads)     RunnerSetThreads     = nullptr;
  decltype (&JxlResizableParallelRunnerDestroy)        RunnerDestroy        = nullptr;
  decltype (&JxlResizableParallelRunner)               Runner               = nullptr;
};

// libjxl's functions; available is false (and is looked for again next time) while its DLLs cannot be loaded
static const jxl_api_s&
_JXL (void)
{
  static std::mutex lock;
  static jxl_api_s  api;

  std::lock_guard <std::mutex> guard (lock);

  if (api.available)
    return api;

  const HMODULE hModJXL        = LoadLibraryW (L"jxl.dll");
  const HMODULE hModJXLThreads = LoadLibraryW (L"jxl_threads.dll");

  if (hModJXL == nullptr || hModJXLThreads == nullptr)
    return api;

#define SKIV_JXL_PROC(mod,field,name) api.field = reinterpret_cast <decltype (api.field)> (GetProcAddress (mod, name))
  SKIV_JXL_PROC (hModJXL,        DecoderCreate,                   "JxlDecoderCreate");
  SKIV_JXL_PROC (hModJXL,        DecoderDestroy,                  "JxlDecoderDestroy");
  SKIV_JXL_PROC (hModJXL,        DecoderSubscribeEvents,          "JxlDecoderSubscribeEvents");
  SKIV_JXL_PROC (hModJXL,        DecoderSetInput,                 "JxlDecoderSetInput");
  SKIV_JXL_PROC (hModJXL,        DecoderCloseInput,               "JxlDecoderCloseInput");
  SKIV_JXL_PROC (hModJXL,        DecoderProcessInput,             "JxlDecoderProcessInput");
  SKIV_JXL_PROC (hModJXL,        DecoderGetBasicInfo,             "JxlDecoderGetBasicInfo");
  SKIV_JXL_PROC (hModJXL,        DecoderGetFrameHeader,           "JxlDecoderGetFrameHeader");
  SKIV_JXL_PROC (hModJXL,        DecoderImageOutBufferSize,       "JxlDecoderImageOutBufferSize");
  SKIV_JXL_PROC (hModJXL,        DecoderSetImageOutBuffer,        "JxlDecoderSetImageOutBuffer");
  SKIV_JXL_PROC (hModJXL,        DecoderSetParallelRunner,        "JxlDecoderSetParallelRunner");
  SKIV_JXL_PROC (hModJXL,        DecoderSetPreferredColorProfile, "JxlDecoderSetPreferredColorProfile");
  SKIV_JXL_PROC (hModJXL,        DecoderGetColorAsEncodedProfile, "JxlDecoderGetColorAsEncodedProfile");
  SKIV_JXL_PROC (hModJXL,        DecoderGetICCProfileSize,        "JxlDecoderGetICCProfileSize");
  SKIV_JXL_PROC (hModJXL,        DecoderGetColorAsICCProfile,     "JxlDecoderGetColorAsICCProfile");
  SKIV_JXL_PROC (hModJXLThreads, RunnerCreate,                    "JxlResizableParallelRunnerCreate");
  SKIV_JXL_PROC (hModJXLThreads, RunnerSuggestThreads,            "JxlResizableParallelRunnerSuggestThreads");
  SKIV_JXL_PROC (hModJXLThreads, RunnerSetThreads,                "JxlResizableParallelRunnerSetThreads");
  SKIV_JXL_PROC (hModJXLThreads, RunnerDestroy,                   "JxlResizableParallelRunnerDestroy");
  SKIV_JXL_PROC (hModJXLThreads, Runner,                          "JxlResizableParallelRunner");
#undef SKIV_JXL_PROC

  api.available =
    api.DecoderCreate         != nullptr && api.DecoderDestroy                  != nullptr && api.DecoderSubscribeEvents          != nullptr &&
    api.DecoderSetInput       != nullptr && api.DecoderCloseInput               != nullptr && api.DecoderProcessInput             != nullptr &&
    api.DecoderGetBasicInfo   != nullptr && api.DecoderGetFrameHeader           != nullptr && api.DecoderImageOutBufferSize       != nullptr &&
    api.DecoderSetImageOutBuffer != nullptr && api.DecoderSetParallelRunner     != nullptr && api.DecoderSetPreferredColorProfile != nullptr &&
    api.DecoderGetColorAsEncodedProfile != nullptr &&
    api.RunnerCreate          != nullptr && api.RunnerSuggestThreads            != nullptr && api.RunnerSetThreads                != nullptr &&
    api.RunnerDestroy         != nullptr && api.Runner                          != nullptr;

  return api;
}

// A JPEG XL file, by its signature (a naked codestream, or the ISOBMFF-based container)
static bool
_IsJXL (const uint8_t* data, size_t size)
{
  static constexpr uint8_t container [] = { 0x00, 0x00, 0x00, 0x0C, 0x4A, 0x58, 0x4C, 0x20, 0x0D, 0x0A, 0x87, 0x0A };

  return (size >= 2                  && data [0] == 0xFF && data [1] == 0x0A) ||
         (size >= sizeof (container) && memcmp (data, container, sizeof (container)) == 0);
}

// A decoder of libjxl's, and the threads it decodes with; both destroyed with it
struct jxl_decoder_s
{
  const jxl_api_s& jxl;
  JxlDecoder*      decoder = nullptr;
  void*            runner  = nullptr;

  explicit jxl_decoder_s (const jxl_api_s& api) : jxl (api)
  {
    if (! jxl.available)
      return;

    decoder = jxl.DecoderCreate (nullptr);
    runner  = jxl.RunnerCreate  (nullptr);

    if (decoder != nullptr && runner != nullptr && JXL_DEC_SUCCESS != jxl.DecoderSetParallelRunner (decoder, jxl.Runner, runner))
    {
      jxl.DecoderDestroy (decoder);
      decoder = nullptr;
    }
  }

 ~jxl_decoder_s (void)
  {
    if (decoder != nullptr) jxl.DecoderDestroy (decoder);
    if (runner  != nullptr) jxl.RunnerDestroy  (runner);
  }

  jxl_decoder_s            (const jxl_decoder_s&) = delete;
  jxl_decoder_s& operator= (const jxl_decoder_s&) = delete;

  explicit operator bool (void) const { return decoder != nullptr && runner != nullptr; }
};

// JXL_DEC_COLOR_ENCODING: the image's own colors (into color, before scRGB is asked for: an encoded color space, whose
//   enums are cICP's numbers, or else an ICC profile), then asks for scRGB (unless linear is false: the image's own colors
//     then, see _DecodeJXL); actual: the colors libjxl hands over then
static void
_JXLReadColors (const jxl_api_s& jxl, JxlDecoder* decoder, color_source_s& color, JxlColorEncoding& actual, bool linear = true)
{
  JxlColorEncoding original = { };
  color.origin = "JPEG XL";

  if (JXL_DEC_SUCCESS == jxl.DecoderGetColorAsEncodedProfile (decoder, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &original) &&
      original.color_space != JXL_COLOR_SPACE_XYB && original.color_space != JXL_COLOR_SPACE_UNKNOWN)
  {
    color.has_cicp   = true;
    color.full_range = 1;
    color.primaries  =
      (original.color_space == JXL_COLOR_SPACE_GRAY)                                            ?  1 : // Gray: Rec. 709 white
      (original.primaries   == JXL_PRIMARIES_P3 && original.white_point == JXL_WHITE_POINT_D65) ? 12 : // Display P3
      (original.primaries   == JXL_PRIMARIES_CUSTOM)                                            ?  2 :
                                          static_cast <uint8_t> (original.primaries);
    color.transfer   =
      (original.transfer_function == JXL_TRANSFER_FUNCTION_GAMMA) ? 2 : static_cast <uint8_t> (original.transfer_function);

    if (original.transfer_function == JXL_TRANSFER_FUNCTION_GAMMA)
      color.gamma = static_cast <uint32_t> (original.gamma * 100000.0 + 0.5);
  }

  else if (jxl.DecoderGetICCProfileSize != nullptr && jxl.DecoderGetColorAsICCProfile != nullptr)
  {
    size_t icc_size = 0;

    if (JXL_DEC_SUCCESS == jxl.DecoderGetICCProfileSize (decoder, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &icc_size) && icc_size > 0)
    {
      std::vector <uint8_t> icc (icc_size);

      if (JXL_DEC_SUCCESS == jxl.DecoderGetColorAsICCProfile (decoder, JXL_COLOR_PROFILE_TARGET_ORIGINAL, icc.data (), icc.size ()))
        _SetICC (color, icc.data (), icc.size ());
    }
  }

  static constexpr JxlColorEncoding
    scrgb_encoding = { .color_space       = JXL_COLOR_SPACE_RGB,
                       .white_point       = JXL_WHITE_POINT_D65,
                       .primaries         = JXL_PRIMARIES_SRGB,
                       .transfer_function = JXL_TRANSFER_FUNCTION_LINEAR,
                       .rendering_intent  = JXL_RENDERING_INTENT_PERCEPTUAL };

  if (linear && JXL_DEC_SUCCESS != jxl.DecoderSetPreferredColorProfile (decoder, &scrgb_encoding))
    PLOG_ERROR << "JxlDecoderSetPreferredColorProfile failed";

  actual = { };

  if (JXL_DEC_SUCCESS != jxl.DecoderGetColorAsEncodedProfile (decoder, JXL_COLOR_PROFILE_TARGET_DATA, &actual))
    PLOG_ERROR << "jxlDecoderGetColorAsEncodedProfile failed";
}

// An image as libjxl decoded it (RGBA, 32-bit floats; its colors: actual, the image's own: color) made scRGB (half floats),
//   into out. img is converted in place on the way. belowZero: a pixel is outside of sRGB (a channel below 0); aboveOne:
//     one goes above SDR white (a luminance over 1.0). verbose: the conversion is logged (not for each frame of an animation).
static bool
_JXLToScRGB (DirectX::ScratchImage& img, const JxlColorEncoding& actual, const color_source_s& color, float intensity_target,
             DirectX::ScratchImage& out, bool& belowZero, bool& aboveOne, bool verbose)
{
  using namespace DirectX;

  const XMVECTOR vRelativeToAbsoluteNits =
    XMVectorReplicate (intensity_target != 255.0f ? intensity_target / 80.0f
                                                  : 1.0f);

  const bool bIsHDR10 =
    actual.primaries         == JXL_PRIMARIES_2100 &&
    actual.transfer_function == JXL_TRANSFER_FUNCTION_PQ;

  // PQ of Rec. 709 or P3 primaries (an XYB image handed over in its own colors, see _DecodeJXL)
  const bool bIsOtherPQ =
    actual.transfer_function == JXL_TRANSFER_FUNCTION_PQ &&
   (actual.primaries         == JXL_PRIMARIES_SRGB ||
    actual.primaries         == JXL_PRIMARIES_P3);

  const bool bIsRec709Linear =
    actual.primaries         == JXL_PRIMARIES_SRGB &&
    actual.transfer_function == JXL_TRANSFER_FUNCTION_LINEAR;

  // HLG (BT.2100), as libjxl hands it over unconverted (all but XYB images): decoded for a 1,000-nit display
  //   (_HLGToDisplay), then its primaries (Rec. 2020, Rec. 709 or P3) converted to scRGB's
  const bool bIsHLG =
    actual.transfer_function == JXL_TRANSFER_FUNCTION_HLG &&
   (actual.primaries         == JXL_PRIMARIES_2100 ||
    actual.primaries         == JXL_PRIMARIES_SRGB ||
    actual.primaries         == JXL_PRIMARIES_P3);

  const uint8_t hlgPrimaries = (actual.primaries == JXL_PRIMARIES_SRGB) ?  1 :
                               (actual.primaries == JXL_PRIMARIES_P3)   ? 12 : 9;
  const float*  hlgWeights   = _LuminanceWeights (hlgPrimaries);

  PLOG_INFO_IF (verbose && bIsHLG) << "HLG JPEG XL image: decoded as for a 1,000-nit display";

  if (verbose && actual.white_point != JXL_WHITE_POINT_D65)
  {
    PLOG_WARNING << "Unexpected non-D65 white point";
  }

  // libjxl converts only XYB encoded images (lossy ones) into the scRGB asked for, even with its color management
  //   set (libjxl 0.10): any other comes as it is encoded (sRGB, Display P3...). Those are converted here (with
  //     Little CMS, see color_convert.inl), as they were otherwise taken as scRGB (shown washed out, and of the
  //       wrong colors).
  bool bConvertedHere = false;

  if (! (bIsHDR10 || bIsOtherPQ || bIsRec709Linear || bIsHLG))
  {
    cmsHPROFILE           source = _CreateSDRSourceProfile (color);
    const DirectX::Image* data   = img.GetImage (0, 0, 0);

    if (source != nullptr && data != nullptr)
      bConvertedHere =
        _ConvertToScRGB (source, TYPE_RGBA_FLT, data->pixels, data->rowPitch, data->pixels, data->rowPitch,
                         static_cast <uint32_t> (data->width), static_cast <uint32_t> (data->height), TYPE_RGBA_FLT);

    if (source != nullptr)
      cmsCloseProfile (source);

    if (! verbose)
      ;
    else if (bConvertedHere)
      PLOG_INFO    << "Converted the JPEG XL image's colors (" << _DescribeColorSource (color) << ") to scRGB";
    else
      PLOG_WARNING << "Encoded image is neither HDR10 nor scRGB, and could not be converted ("
                   << _DescribeColorSource (color) << ")";
  }

  const DirectX::Image* in = img.GetImage (0, 0, 0);

  if (in == nullptr || in->format != DXGI_FORMAT_R32G32B32A32_FLOAT ||
      FAILED (out.Initialize2D (DXGI_FORMAT_R16G16B16A16_FLOAT, in->width, in->height, 1, 1)))
    return false;

  const DirectX::Image& dst = *out.GetImage (0, 0, 0);
  std::atomic <bool>    anyWCG = false,
                        anyHDR = false;

  // Spread over the CPU's threads (as each frame of an animation is converted)
  _ForRows (static_cast <uint32_t> (in->height), [&](uint32_t first, uint32_t last)
  {
    bool rowsWCG = false,
         rowsHDR = false;

    for (uint32_t y = first; y < last; y++)
    {
      const XMFLOAT4* src = reinterpret_cast <const XMFLOAT4*> (in->pixels + y * in->rowPitch);
            uint16_t* row = reinterpret_cast <      uint16_t*> (dst.pixels + y * dst.rowPitch);

      for (size_t j = 0; j < in->width; ++j, row += 4)
      {
        XMVECTOR v  = XMLoadFloat4 (&src [j]);
        float    vW = src [j].w;

        if (bIsRec709Linear || bConvertedHere)
        {
          v =
            XMVectorMultiply (v, vRelativeToAbsoluteNits);
        }

        else if (bIsHDR10)
        {
          v =
            XMVector3Transform (SKIV_Image_PQToLinear (v), c_Bt2100toscRGB);
        }

        else if (bIsOtherPQ)
        {
          const XMVECTOR l = SKIV_Image_PQToLinear (v);

          v = (hlgPrimaries == 1) ? XMVectorScale (l, 125.0f)
                                  : XMVectorScale (XMVector3Transform (l, c_fromDCIP3to709), 125.0f);
        }

        else if (bIsHLG)
        {
          const float signal [3] = { XMVectorGetX (v), XMVectorGetY (v), XMVectorGetZ (v) };
          float       light  [3];
          _HLGToDisplay (signal, hlgWeights, light);

          const XMVECTOR l = XMVectorSet (light [0], light [1], light [2], 0.0f);

          v = (hlgPrimaries == 1)  ? XMVectorScale (l, 125.0f) :
              (hlgPrimaries == 12) ? XMVectorScale (XMVector3Transform (l, c_fromDCIP3to709), 125.0f)
                                   : XMVector3Transform (l, c_Bt2100toscRGB);
        }

        // Outside of sRGB: a channel below 0 (past rounding). Above SDR white: its luminance over 1.0, as a
        //   channel over 1.0 is also what colors outside of sRGB have (Display P3 red is 1.22 in scRGB).
        static const XMVECTOR vRounding  = XMVectorReplicate (-0.0001f);
        static const XMVECTOR vLuminance = XMVectorSet (0.2126f, 0.7152f, 0.0722f, 0.0f);

        uint32_t xm_test_rec709 = 0x0;

        if (XMVectorGreaterOrEqualR (&xm_test_rec709, XMVectorSetW (v, 1.0f), vRounding);
            XMComparisonAnyFalse    ( xm_test_rec709))
        {
          rowsWCG = true;
        }

        if (XMVectorGetX (XMVector3Dot (v, vLuminance)) > 1.001f)
        {
          rowsHDR = true;
        }

        row [0] = _FloatToHalf (XMVectorGetX (v));
        row [1] = _FloatToHalf (XMVectorGetY (v));
        row [2] = _FloatToHalf (XMVectorGetZ (v));
        row [3] = _FloatToHalf (vW);
      }
    }

    if (rowsWCG) anyWCG = true;
    if (rowsHDR) anyHDR = true;
  });

  belowZero = anyWCG;
  aboveOne  = anyHDR;

  return true;
}

// An animated JPEG XL image (its basic info says so): its size, how many frames it has (as libjxl coalesces them: those
//   shown), its colors, and its intensity target. False if it is not one, or cannot be read. Frames are skipped, not decoded.
static bool
_ScanJXL (const uint8_t* data, size_t size, uint32_t& width, uint32_t& height, uint32_t& count, color_source_s& color,
          float& intensity_target, uint32_t& bpc, uint32_t& channels)
{
  const jxl_api_s& jxl = _JXL ( );
  jxl_decoder_s    dec (jxl);

  if (! dec || JXL_DEC_SUCCESS != jxl.DecoderSubscribeEvents (dec.decoder, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FRAME))
    return false;

  jxl.DecoderSetInput   (dec.decoder, data, size);
  jxl.DecoderCloseInput (dec.decoder);

  JxlColorEncoding actual = { };

  color = { };
  count = 0;

  for (;;)
  {
    switch (jxl.DecoderProcessInput (dec.decoder))
    {
      case JXL_DEC_BASIC_INFO:
      {
        JxlBasicInfo info = { };

        if (JXL_DEC_SUCCESS != jxl.DecoderGetBasicInfo (dec.decoder, &info) || ! info.have_animation)
          return false;

        width            = info.xsize;
        height           = info.ysize;
        intensity_target = info.intensity_target;
        bpc              = info.bits_per_sample;
        channels         = info.num_color_channels;
        break;
      }

      case JXL_DEC_COLOR_ENCODING:
        _JXLReadColors (jxl, dec.decoder, color, actual);
        break;

      case JXL_DEC_FRAME:
        // (Past the most that can be played: no need to count further)
        if (++count > s_animMaxFrames)
          return true;
        break;

      case JXL_DEC_SUCCESS:
        return true;

      default: // An error, or the file breaks off
        return (count > 0);
    }
  }
}

using jxl_on_frame_fn = std::function <bool (const DirectX::Image&, uint32_t, bool, bool)>;

// One pass of _DecodeJXL: linear, whether libjxl is asked for scRGB (see _JXLReadColors); the first skip frames are only
//   decoded (handed over already). failed: libjxl failed on a frame (not the file breaking off, nor onFrame stopping it).
static int
_DecodeJXLPass (const uint8_t* data, size_t size, const jxl_on_frame_fn& onFrame, bool linear, int skip, bool& failed)
{
  failed = false;

  const jxl_api_s& jxl = _JXL ( );
  jxl_decoder_s    dec (jxl);

  if (! dec || JXL_DEC_SUCCESS != jxl.DecoderSubscribeEvents (dec.decoder, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING |
                                                                           JXL_DEC_FRAME      | JXL_DEC_FULL_IMAGE))
    return -1;

  jxl.DecoderSetInput   (dec.decoder, data, size);
  jxl.DecoderCloseInput (dec.decoder);

  static constexpr JxlPixelFormat format = { 4, JXL_TYPE_FLOAT, JXL_NATIVE_ENDIAN, 0 };

  JxlBasicInfo          info   = { };
  JxlColorEncoding      actual = { };
  color_source_s        color;
  DirectX::ScratchImage pixels,  // As libjxl hands a frame over (RGBA, 32-bit floats)
                        scrgb;   //   ... made scRGB (half floats)
  uint32_t              delay  = 0;
  int                   frames = 0;

  for (;;)
  {
    switch (jxl.DecoderProcessInput (dec.decoder))
    {
      case JXL_DEC_BASIC_INFO:
        if (JXL_DEC_SUCCESS != jxl.DecoderGetBasicInfo (dec.decoder, &info) || info.xsize == 0 || info.ysize == 0)
          return -1;

        jxl.RunnerSetThreads (dec.runner, std::max (8U, jxl.RunnerSuggestThreads (info.xsize, info.ysize)));
        break;

      case JXL_DEC_COLOR_ENCODING:
        _JXLReadColors (jxl, dec.decoder, color, actual, linear);
        break;

      case JXL_DEC_FRAME:
      {
        JxlFrameHeader header = { };

        if (JXL_DEC_SUCCESS != jxl.DecoderGetFrameHeader (dec.decoder, &header))
          return (frames > 0) ? frames : -1;

        // Ticks, of tps_denominator / tps_numerator seconds; frames of none (the last one may be) are shown for 100 ms
        const uint64_t num = info.animation.tps_numerator,
                       den = info.animation.tps_denominator;
        const uint64_t us  = (num == 0) ? 0 : (static_cast <uint64_t> (header.duration) * den * 1000000) / num;

        delay = (us == 0) ? 100000 : static_cast <uint32_t> (std::min <uint64_t> (us, UINT32_MAX));
        break;
      }

      case JXL_DEC_NEED_IMAGE_OUT_BUFFER:
      {
        size_t needed = 0;

        if ((pixels.GetImageCount ( ) == 0 &&
             FAILED (pixels.Initialize2D (DXGI_FORMAT_R32G32B32A32_FLOAT, info.xsize, info.ysize, 1, 1))) ||
            JXL_DEC_SUCCESS != jxl.DecoderImageOutBufferSize (dec.decoder, &format, &needed) || needed != pixels.GetPixelsSize ( ) ||
            JXL_DEC_SUCCESS != jxl.DecoderSetImageOutBuffer  (dec.decoder, &format, pixels.GetPixels ( ), pixels.GetPixelsSize ( )))
          return (frames > 0) ? frames : -1;
        break;
      }

      case JXL_DEC_FULL_IMAGE:
      {
        // Handed over before (by the pass that failed)
        if (frames < skip)
        {
          frames++;
          break;
        }

        bool belowZero = false,
             aboveOne  = false;

        if (! _JXLToScRGB (pixels, actual, color, info.intensity_target, scrgb, belowZero, aboveOne, frames == 0))
          return (frames > 0) ? frames : -1;

        frames++;

        if (! onFrame (*scrgb.GetImage (0, 0, 0), delay, belowZero, aboveOne))
          return frames;
        break;
      }

      case JXL_DEC_SUCCESS:
        return (frames > 0) ? frames : -1;

      case JXL_DEC_ERROR:
        failed = true;
        return (frames > 0) ? frames : -1;

      default: // The file breaks off: the frames it has
        return (frames > 0) ? frames : -1;
    }
  }
}

// Decodes the frames of an animated JPEG XL image (coalesced, as they are shown), handing each over to onFrame made
//   scRGB (half floats), with how long it is shown (microseconds), until it returns false; with whether its pixels go
//     outside of sRGB (belowZero), and above SDR white (aboveOne). How many frames were decoded, or -1 if none could be.
//
//   libjxl (0.10.2, as SKIV downloads it) fails on the second frame of some animations (layered ones, with alpha) when it
//     is asked both to hand them over as scRGB (converting them itself) and to coalesce them. Those are decoded again
//       then, in their own colors (original: from then on), which _JXLToScRGB converts (sRGB and the like with Little
//         CMS; PQ and HLG itself).
static int
_DecodeJXL (const uint8_t* data, size_t size, const jxl_on_frame_fn& onFrame, bool& original)
{
  bool failed = false;
  int  frames = _DecodeJXLPass (data, size, onFrame, ! original, 0, failed);

  if (failed && ! original && frames > 0)
  {
    PLOG_WARNING << "libjxl could not decode frame " << (frames + 1) << " of the animated JPEG XL image as scRGB: decoding it "
                    "in its own colors instead";

    original = true;
    frames   = _DecodeJXLPass (data, size, onFrame, false, frames, failed);
  }

  return frames;
}

#pragma endregion
#endif

#pragma region HDR


// Whether an image's colors are HDR (a PQ or HLG transfer: its cICP, or else its ICC profile's cicp tag, by the precedence
//   of _IsHDR10ColorSource), and its primaries (a cICP code) and whether it is HLG then
static bool
_HDRTransfer (const color_source_s& cs, uint8_t& primaries, bool& hlg)
{
  uint8_t transfer = 0;

  primaries = 0;

  if (cs.has_cicp && (cs.cicp_first || cs.icc.empty ( )))
    primaries = cs.primaries,     transfer = cs.transfer;

  else if (cs.icc_has_cicp)
    primaries = cs.icc_primaries, transfer = cs.icc_transfer;

  hlg = (transfer == 18);

  return (transfer == 16 || transfer == 18);
}

// The matrix from an HDR image's primaries (a cICP code) to scRGB, display light 1.0 (10,000 nits) being 125 (_HDRToScRGB's)
static DirectX::XMMATRIX
_HDRPrimariesToScRGB (uint8_t primaries)
{
  using namespace DirectX;

  return
    (primaries ==  1) ? XMMatrixScaling (125.0f, 125.0f, 125.0f) :
    (primaries == 11 ||
     primaries == 12) ? c_fromDCIP3to709 * XMMatrixScaling (125.0f, 125.0f, 125.0f) :
    (primaries ==  5 ||
     primaries ==  6) ? c_from601to709   * XMMatrixScaling (125.0f, 125.0f, 125.0f) :
    (primaries == 10) ? c_fromXYZto709   * XMMatrixScaling (125.0f, 125.0f, 125.0f)
                      : c_Bt2100toscRGB;
}

// The display light of 16-bit code values (0 to 65535) of an HDR signal, looked up rather than computed for each pixel:
//   PQ (1.0: 10,000 nits, SKIV_Image_PQToLinear), and HLG's scene light (its inverse OETF, the first half of _HLGToDisplay)
struct hdr_luts_s
{
  std::vector <float> pq,
                      hlgScene;
};

static const hdr_luts_s&
_HDRLUTs (void)
{
  static const hdr_luts_s luts = [](void)
  {
    constexpr float a = 0.17883277f,
                    b = 0.28466892f,
                    c = 0.55991073f;

    hdr_luts_s l;
    l.pq.      resize (65536);
    l.hlgScene.resize (65536);

    for (uint32_t i = 0; i < 65536; i++)
    {
      const float e = static_cast <float> (i) / 65535.0f;

      l.pq       [i] = DirectX::XMVectorGetX (SKIV_Image_PQToLinear (DirectX::XMVectorReplicate (e)));
      l.hlgScene [i] = (e <= 0.5f) ? (e * e / 3.0f) : ((std::exp ((e - c) / a) + b) / 12.0f);
    }

    return l;
  } ( );

  return luts;
}

// Makes pixels of an HDR signal (PQ or HLG, 16-bit code values) scRGB: to display light (HLG: for a 1,000-nit display,
//   as _HLGToDisplay), then its primaries (a cICP code) to scRGB's (_HDRPrimariesToScRGB). Any thread.
struct hdr_pixel_s
{
  const float* pq       = nullptr;
  const float* hlgScene = nullptr;
  const float* weights  = nullptr;
  bool         hlg      = false;
  float        m [3][3] = { };

  hdr_pixel_s (uint8_t primaries, bool isHLG)
  {
    const hdr_luts_s& luts = _HDRLUTs ( );

    pq       = luts.pq.data ( );
    hlgScene = luts.hlgScene.data ( );
    weights  = _LuminanceWeights (primaries);
    hlg      = isHLG;

    DirectX::XMFLOAT4X4 matrix;
    DirectX::XMStoreFloat4x4 (&matrix, _HDRPrimariesToScRGB (primaries));

    for (int r = 0; r < 3; r++)
      for (int c = 0; c < 3; c++)
        m [r][c] = matrix.m [r][c];
  }

  // r, g, b: code values; out: scRGB, as half floats (RGB)
  void operator () (uint16_t r, uint16_t g, uint16_t b, uint16_t out [3]) const
  {
    float l [3];

    if (hlg)
    {
      const float s [3] = { hlgScene [r], hlgScene [g], hlgScene [b] };
      const float y     = weights [0] * s [0] + weights [1] * s [1] + weights [2] * s [2];
      const float gain  = (y > 0.0f) ? 0.1f * std::pow (y, 0.2f) : 0.0f; // (See _HLGToDisplay)

      l [0] = gain * s [0]; l [1] = gain * s [1]; l [2] = gain * s [2];
    }

    else
    {
      l [0] = pq [r]; l [1] = pq [g]; l [2] = pq [b];
    }

    for (int c = 0; c < 3; c++)
      out [c] = _FloatToHalf (l [0] * m [0][c] + l [1] * m [1][c] + l [2] * m [2][c]);
  }
};

// An HDR image's signal (PQ or HLG, as encoded: 0 to 1, of any format DirectXTex reads) made scRGB (half floats), into
//   out: see hdr_pixel_s. As the still AVIF decoder converts them; primaries it does not know are taken as Rec. 2020's.
//     Spread over the CPU's threads; the signal as 16-bit code values (a PNG's, as they are; others are converted to them).
static bool
_HDRToScRGB (const DirectX::Image& signal, uint8_t primaries, bool hlg, DirectX::ScratchImage& out)
{
  using namespace DirectX;

  ScratchImage codes;

  if (signal.format != DXGI_FORMAT_R16G16B16A16_UNORM &&
      FAILED (Convert (signal, DXGI_FORMAT_R16G16B16A16_UNORM, TEX_FILTER_DEFAULT, 0.0f, codes)))
    return false;

  const Image& in = (codes.GetImageCount ( ) > 0) ? *codes.GetImage (0, 0, 0) : signal;

  if (FAILED (out.Initialize2D (DXGI_FORMAT_R16G16B16A16_FLOAT, in.width, in.height, 1, 1)))
    return false;

  const Image&      dst   = *out.GetImage (0, 0, 0);
  const hdr_pixel_s pixel (primaries, hlg);

  _ForRows (static_cast <uint32_t> (in.height), [&](uint32_t first, uint32_t last)
  {
    for (uint32_t y = first; y < last; y++)
    {
      const uint16_t* src = reinterpret_cast <const uint16_t*> (in.pixels  + y * in.rowPitch);
            uint16_t* row = reinterpret_cast <      uint16_t*> (dst.pixels + y * dst.rowPitch);

      for (size_t x = 0; x < in.width; x++, src += 4, row += 4)
      {
        pixel (src [0], src [1], src [2], row);
        row [3] = _FloatToHalf (static_cast <float> (src [3]) / 65535.0f);
      }
    }
  });

  return true;
}

#pragma endregion

#pragma region AnimatedImages

#pragma region AVIF

// Animated AVIF (an image sequence, by libavif: see isAVIFEncoderAvailable, which loads it). Not in animated_images.inl,
//   which is shared with SKIF and does not use libavif. Each frame is a whole image (no blending, nor disposal).

// Whether a file is an AVIF image sequence: its ftyp box has the brand avis (as its own, or among the compatible ones)
static bool
_IsAVIFSequence (const uint8_t* data, size_t size)
{
  if (size < 16 || memcmp (data + 4, "ftyp", 4) != 0)
    return false;

  const size_t box = std::min (static_cast <size_t> (_ReadBE32 (data)), size);

  for (size_t brand = 8; brand + 4 <= box; brand += 4)
  {
    if (brand == 12) // The minor version
      continue;

    if (memcmp (data + brand, "avis", 4) == 0)
      return true;
  }

  return false;
}

static bool
_IsAVIFSequenceFile (const std::wstring& path)
{
  uint8_t       head [256] = { };
  std::ifstream stream (std::filesystem::path (path), std::ios::binary);

  stream.read (reinterpret_cast <char*> (head), sizeof (head));
  return _IsAVIFSequence (head, static_cast <size_t> (stream.gcount ( )));
}

#ifdef _M_X64
// Whether a file is an animated JPEG XL image (its basic info says so): read by libjxl, if it is loaded (isJXLDecoderAvailable)
static bool
_IsJXLAnimationFile (const std::wstring& path)
{
  uint8_t       head [12] = { };
  std::ifstream stream (std::filesystem::path (path), std::ios::binary);

  if (! stream.read (reinterpret_cast <char*> (head), sizeof (head)) || ! _IsJXL (head, sizeof (head)))
    return false;

  const jxl_api_s& jxl = _JXL ( );
  jxl_decoder_s    dec (jxl);

  if (! dec || JXL_DEC_SUCCESS != jxl.DecoderSubscribeEvents (dec.decoder, JXL_DEC_BASIC_INFO))
    return false;

  // The basic info is in the first few KB (of the codestream, or of the container's boxes before it)
  std::vector <char> data (64 * 1024);

  stream.seekg (0);
  stream.read  (data.data ( ), data.size ( ));

  jxl.DecoderSetInput   (dec.decoder, reinterpret_cast <const uint8_t*> (data.data ( )), static_cast <size_t> (stream.gcount ( )));
  jxl.DecoderCloseInput (dec.decoder);

  JxlBasicInfo info = { };

  return JXL_DEC_BASIC_INFO == jxl.DecoderProcessInput (dec.decoder) &&
         JXL_DEC_SUCCESS    == jxl.DecoderGetBasicInfo (dec.decoder, &info) && info.have_animation;
}
#endif

bool
SKIV_IsAnimatedFile (const std::wstring& path)
{
  return IsAnimatedImageFile (path) || _IsAVIFSequenceFile (path)
#ifdef _M_X64
    || _IsJXLAnimationFile (path)
#endif
    ;
}

// The decoder (libavif's), set up for the file in data; nullptr if libavif is missing or cannot parse it
static avifDecoder*
_OpenAVIF (const uint8_t* data, size_t size)
{
  if (! isAVIFEncoderAvailable ())
    return nullptr;

  avifDecoder* decoder = SK_avifDecoderCreate ( );

  if (decoder == nullptr)
    return nullptr;

  decoder->maxThreads = static_cast <int> (std::clamp (std::thread::hardware_concurrency ( ), 1u, 64u));

  if (SK_avifDecoderSetIOMemory (decoder, data, size) != AVIF_RESULT_OK ||
      SK_avifDecoderParse       (decoder)             != AVIF_RESULT_OK || decoder->image == nullptr)
  {
    PLOG_ERROR << "libavif could not read the animated image: " << decoder->diag.error;
    SK_avifDecoderDestroy (decoder);
    return nullptr;
  }

  return decoder;
}

// The size of an AVIF image sequence, how many frames it has, and its colors (as the still AVIF decoder reads them). False
//   if it cannot be played (not a sequence). HDR ones (PQ, HLG) are played in HDR: see _CreateYUVFrame and _AVIFFrameToScRGB.
static bool
_ScanAVIF (const uint8_t* data, size_t size, uint32_t& width, uint32_t& height, uint32_t& count, color_source_s& color,
           uint32_t& depth)
{
  avifDecoder* decoder = _OpenAVIF (data, size);

  if (decoder == nullptr)
    return false;

  // Colors only in the AV1 bitstream (no colr box): libavif knows them once a frame is decoded
  if (decoder->image->colorPrimaries          == AVIF_COLOR_PRIMARIES_UNSPECIFIED &&
      decoder->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED)
    SK_avifDecoderNextImage (decoder);

  const avifImage* image = decoder->image;

  width  = image->width;
  height = image->height;
  depth  = image->depth;
  count  = static_cast <uint32_t> (std::max (decoder->imageCount, 0));

  color            = { };
  color.origin     = "AVIF";
  color.has_cicp   = (image->colorPrimaries          != AVIF_COLOR_PRIMARIES_UNSPECIFIED ||
                      image->transferCharacteristics != AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED);
  color.primaries  = static_cast <uint8_t> (image->colorPrimaries);
  color.transfer   = static_cast <uint8_t> (image->transferCharacteristics);
  color.matrix     = static_cast <uint8_t> (image->matrixCoefficients);
  color.full_range = (image->yuvRange == AVIF_RANGE_FULL) ? 1 : 0;

  _SetICC (color, image->icc.data, image->icc.size);

  SK_avifDecoderDestroy (decoder);
  return true;
}

// A frame of an HDR AVIF image sequence (as libavif decodes it: YUV) as its signal, RGBA half floats (PQ or HLG, 0 to 1:
//   made scRGB by _HDRToScRGB), into signal. False if it could not be converted.
static bool
_AVIFFrameToSignal (const avifImage* frame, int threads, DirectX::ScratchImage& signal)
{
  avifRGBImage rgb;
  SK_avifRGBImageSetDefaults (&rgb, frame);
  rgb.format      = AVIF_RGB_FORMAT_RGBA;
  rgb.depth       = 16;
  rgb.isFloat     = AVIF_TRUE;
  rgb.ignoreAlpha = AVIF_FALSE;
  rgb.maxThreads  = threads;

  if (SK_avifRGBImageAllocatePixels (&rgb) != AVIF_RESULT_OK)
    return false;

  bool converted = (SK_avifImageYUVToRGB (frame, &rgb) == AVIF_RESULT_OK);

  if (converted && (signal.GetImageCount ( ) == 0 || signal.GetMetadata ( ).width  != frame->width
                                                  || signal.GetMetadata ( ).height != frame->height))
    converted = SUCCEEDED (signal.Initialize2D (DXGI_FORMAT_R16G16B16A16_FLOAT, frame->width, frame->height, 1, 1));

  if (converted)
  {
    const DirectX::Image* out = signal.GetImage (0, 0, 0);

    for (uint32_t y = 0; y < frame->height; y++)
      memcpy (out->pixels + y * out->rowPitch, rgb.pixels + static_cast <size_t> (y) * rgb.rowBytes, static_cast <size_t> (frame->width) * 8);
  }

  SK_avifRGBImageFreePixels (&rgb);
  return converted;
}

// A frame of an AVIF image sequence (as libavif decodes it: YUV) as RGBA (8 bpc), width x height, into canvas: by libavif,
//   on the CPU (see _CreateYUVFrame for the GPU's way). False if it could not be converted.
static bool
_AVIFFrameToRGBA (const avifImage* frame, int threads, std::vector <uint8_t>& canvas)
{
  const uint32_t width  = frame->width,
                 height = frame->height;

  avifRGBImage rgb;
  SK_avifRGBImageSetDefaults (&rgb, frame);
  rgb.format      = AVIF_RGB_FORMAT_RGBA;
  rgb.depth       = 8;
  rgb.ignoreAlpha = AVIF_FALSE;
  rgb.maxThreads  = threads;

  if (SK_avifRGBImageAllocatePixels (&rgb) != AVIF_RESULT_OK)
    return false;

  const bool converted = (SK_avifImageYUVToRGB (frame, &rgb) == AVIF_RESULT_OK);

  if (converted)
  {
    canvas.resize (static_cast <size_t> (width) * height * 4);

    for (uint32_t y = 0; y < height; y++)
      memcpy (&canvas [static_cast <size_t> (y) * width * 4], rgb.pixels + static_cast <size_t> (y) * rgb.rowBytes, static_cast <size_t> (width) * 4);
  }

  SK_avifRGBImageFreePixels (&rgb);
  return converted;
}

// Decodes the frames of an AVIF image sequence, handing each over to onFrame as libavif decodes it (YUV: made RGBA by the
//   caller, if it wants it at all, see _AVIFFrameToRGBA), with how long it is shown (in milliseconds), until it returns
//     false. How many frames were decoded, or -1 if none could be.
static int
_DecodeAVIF (const uint8_t* data, size_t size, const std::function <bool (const avifImage*, uint32_t)>& onFrame)
{
  avifDecoder* decoder = _OpenAVIF (data, size);

  if (decoder == nullptr)
    return -1;

  const uint32_t width  = decoder->image->width,
                 height = decoder->image->height;
  int            frames = 0;

  while (SK_avifDecoderNextImage (decoder) == AVIF_RESULT_OK)
  {
    // All the frames of a sequence are its size
    if (decoder->image->width != width || decoder->image->height != height)
      break;

    frames++;

    // (Microseconds: 1/60 s is not a whole number of milliseconds)
    const uint32_t delay = static_cast <uint32_t> (std::clamp (std::llround (decoder->imageTiming.duration * 1000000.0), 1LL, static_cast <long long> (UINT32_MAX)));

    if (! onFrame (decoder->image, delay))
      break;
  }

  SK_avifDecoderDestroy (decoder);
  return (frames > 0) ? frames : -1;
}

#pragma endregion

// A frame of an animated image, as Decode ( ) hands it over: one of
struct anim_frame_s
{
  const uint8_t*        canvas    = nullptr; // The canvas as it is at the frame (RGBA, 8 bpc)
  const uint16_t*       canvas16  = nullptr; //   ... of an HDR APNG (RGBA, 16 bpc: its PQ or HLG signal)
  const avifImage*      yuv       = nullptr; // An AVIF's frame as libavif decodes it (YUV: each of its frames is whole)
  const DirectX::Image* scrgb     = nullptr; // A JPEG XL's frame, made scRGB (half floats; HDR ones keep their range)
  bool                  belowZero = false,   //   ... its pixels go outside of sRGB,
                        aboveOne  = false;   //   ... and above SDR white
};

// An animated image (APNG, GIF, WebP, AVIF, JPEG XL), read and parsed: its canvas, and how many frames it has. Decode ( )
//   hands over its frames (anim_frame_s), and how long each is shown.
struct animated_image_s
{
  std::vector <uint8_t> file;
  apng_s                apng;    // APNG: the parsed frames
  bool                  isGIF  = false;
  bool                  isWebP = false;
  bool                  isAVIF = false;
  bool                  isJXL  = false;
  color_source_s        color;   // AVIF, JPEG XL: its colors (those of the others are read from the file by _ReadColorSource)
  float                 intensity_target = 0.0f; // JPEG XL: its peak (nits)
  mutable bool          jxlOriginal      = false; // JPEG XL: decoded in its own colors (see _DecodeJXL)
  bool                  hdr          = false;    // AVIF, APNG: of a PQ or HLG transfer (_HDRTransfer): frames of scRGB
  bool                  hlg          = false;    //   ... HLG,
  uint8_t               hdrPrimaries = 0;        //   ... and its primaries (a cICP code)
  uint32_t              bpc      = 8,            // Its bits per sample (AVIF, APNG, JPEG XL),
                        channels = 4;            //   ... and color channels
  uint32_t              width  = 0,
                        height = 0,
                        count  = 0;

  using on_frame_fn = std::function <bool (const anim_frame_s& frame, uint32_t delay)>;

  int Decode (const on_frame_fn& onFrame) const
  {
    auto _Canvas = [&](const uint8_t* canvas, uint32_t delay) { return onFrame ({ .canvas = canvas }, delay); };

#ifdef _M_X64
    if (isJXL)
      return _DecodeJXL (file.data ( ), file.size ( ), [&](const DirectX::Image& scrgb, uint32_t delay, bool belowZero, bool aboveOne)
        { return onFrame ({ .scrgb = &scrgb, .belowZero = belowZero, .aboveOne = aboveOne }, delay); }, jxlOriginal);
#endif

    return (isAVIF) ? _DecodeAVIF (file.data ( ), file.size ( ), [&](const avifImage* yuv, uint32_t delay) { return onFrame ({ .yuv = yuv }, delay); }) :
           (isWebP) ? _DecodeWebP (file.data ( ), file.size ( ), _Canvas) :
           (isGIF)  ? _DecodeGIF  (file.data ( ), file.size ( ), _Canvas) :
           (hdr)    ? _DecodeAPNG16 (apng, [&](const uint16_t* canvas, uint32_t delay) { return onFrame ({ .canvas16 = canvas }, delay); })
                    : _DecodeAPNG (apng, _Canvas);
  }
};

// Reads and parses an animated image. False if it is not one (fewer than two frames), is malformed, or is too large.
static bool
_OpenAnimatedImage (const std::wstring& path, animated_image_s& image)
{
  std::error_code ec;
  const auto fileSize = std::filesystem::file_size (std::filesystem::path (path), ec);

  if (ec || fileSize < 16 || fileSize > 1024ULL * 1024 * 1024)
    return false;

  image.file.resize (static_cast <size_t> (fileSize));
  {
    std::ifstream stream (std::filesystem::path (path), std::ios::binary);

    if (! stream.read (reinterpret_cast <char*> (image.file.data ( )), image.file.size ( )))
      return false;
  }

  image.isAVIF = _IsAVIFSequence (image.file.data ( ), image.file.size ( ));
  image.isWebP = _IsWebP         (image.file.data ( ), image.file.size ( ));
  image.isGIF  = (memcmp (image.file.data ( ), "GIF8", 4) == 0);
#ifdef _M_X64
  image.isJXL  = _IsJXL          (image.file.data ( ), image.file.size ( ));

  if (image.isJXL)
  {
    if (! _ScanJXL (image.file.data ( ), image.file.size ( ), image.width, image.height, image.count, image.color, image.intensity_target,
                    image.bpc, image.channels))
      return false;
  }

  else
#endif
  if (image.isAVIF)
  {
    if (! _ScanAVIF (image.file.data ( ), image.file.size ( ), image.width, image.height, image.count, image.color, image.bpc))
      return false;
  }

  else if (image.isWebP)
  {
    if (! _ScanWebP (image.file.data ( ), image.file.size ( ), image.width, image.height, image.count))
      return false;
  }

  else if (image.isGIF)
  {
    if (! _ScanGIF (image.file.data ( ), image.file.size ( ), image.width, image.height, image.count))
      return false;
  }

  else
  {
    if (! _ParseAPNG (image.file.data ( ), image.file.size ( ), image.apng))
      return false;

    image.width  = image.apng.width;
    image.height = image.apng.height;
    image.bpc    = image.apng.ihdr [8];
    image.count  = static_cast <uint32_t> (image.apng.frames.size ( ));
  }

  if (image.count < 2 || image.count > s_animMaxFrames || image.width == 0 || image.height == 0 || image.width > 16384 || image.height > 16384)
  {
    PLOG_WARNING_IF (image.count > s_animMaxFrames) << "Animated image has too many frames to play (" << image.count << ")";
    return false;
  }

  return true;
}

extern concurrency::concurrent_queue <IUnknown *> SKIF_ResourcesToFree;

// A frame of an AVIF image sequence to be made RGBA on the GPU (avif_yuv_cs.hlsl), as libavif's own conversion (on the
//   CPU) takes about four times as long as decoding it: its planes as libavif decoded them (YUV), uploaded as they are by
//     the thread decoding them (_CreateYUVFrame), and the texture they are made into (by the main thread, as only it may
//       use the immediate context: _ConvertYUVFrames, from image_anim_s::update)
struct anim_yuv_s
{
  CComPtr <ID3D11ShaderResourceView>  planes [4]; // Y, U, V, alpha (null: none)
  CComPtr <ID3D11Buffer>              constants;  // (See the shader)
  CComPtr <ID3D11UnorderedAccessView> output;
  UINT                                width  = 0,
                                      height = 0;
  bool                                hdr    = false; // Made scRGB (avif_yuv_hdr_cs.hlsl), from PQ or HLG

  // Pushes its textures to be released
  void Release (void)
  {
    for (auto& plane : planes)
      if (plane.p != nullptr)
        SKIF_ResourcesToFree.push (plane.Detach ( ));

    if (constants.p != nullptr) SKIF_ResourcesToFree.push (constants.Detach ( ));
    if (output.p    != nullptr) SKIF_ResourcesToFree.push (output.Detach    ( ));
  }
};

// The constants of avif_yuv_cs.hlsl for a frame (as libavif converts it: avifImageYUVToRGB). False if the frame is not
//   one the shader makes RGBA (libavif does then): identity, YCgCo, constant luminance and chroma derived matrices, other
//     bit depths, and premultiplied alpha.
struct avif_yuv_constants_s
{
  float    range  [4];
  float    matrix [4];
  float    alpha  [4];
  uint32_t size   [4];
  float    hdr    [4];     // HDR: x: HLG (else PQ); yzw: its primaries' luminance
  float    toScRGB [3][4]; //   ... the rows of the matrix from its primaries to scRGB's
};

static bool
_AVIFYUVConstants (const avifImage* frame, avif_yuv_constants_s& c)
{
  if ((frame->depth != 8 && frame->depth != 10 && frame->depth != 12) || frame->alphaPremultiplied ||
      (frame->yuvFormat != AVIF_PIXEL_FORMAT_YUV444 && frame->yuvFormat != AVIF_PIXEL_FORMAT_YUV422 &&
       frame->yuvFormat != AVIF_PIXEL_FORMAT_YUV420 && frame->yuvFormat != AVIF_PIXEL_FORMAT_YUV400))
    return false;

  // Kr, Kb: as libavif's table has them (BT.601's when the file leaves them unspecified)
  float kr = 0.299f, kb = 0.114f;

  switch (frame->matrixCoefficients)
  {
    case AVIF_MATRIX_COEFFICIENTS_BT709:      kr = 0.2126f; kb = 0.0722f; break;
    case AVIF_MATRIX_COEFFICIENTS_FCC:        kr = 0.30f;   kb = 0.11f;   break;
    case AVIF_MATRIX_COEFFICIENTS_BT470BG:
    case AVIF_MATRIX_COEFFICIENTS_BT601:      kr = 0.299f;  kb = 0.114f;  break;
    case AVIF_MATRIX_COEFFICIENTS_SMPTE240:   kr = 0.212f;  kb = 0.087f;  break;
    case AVIF_MATRIX_COEFFICIENTS_BT2020_NCL: kr = 0.2627f; kb = 0.0593f; break;
    case AVIF_MATRIX_COEFFICIENTS_UNSPECIFIED:
    case 3: /* (reserved) */                                              break;
    default:
      return false;
  }

  const float kg = 1.0f - kr - kb;

  // The sampled values (0 to 1 of the texture's 8 or 16 bits) as code values of the frame's depth, and those made 0 to 1
  //   (chroma: -0.5 to 0.5) by its range
  const float texMax = (frame->depth == 8) ? 255.0f : 65535.0f,
              maxV   = static_cast <float> ((1 << frame->depth) - 1),
              unit   = static_cast <float> (1 << (frame->depth - 8)); // (Limited range: 16 to 235, 16 to 240, times this)

  if (frame->yuvRange == AVIF_RANGE_LIMITED)
  {
    c.range [0] = texMax / (219.0f * unit);  c.range [1] =  -16.0f / 219.0f;
    c.range [2] = texMax / (224.0f * unit);  c.range [3] = -128.0f / 224.0f;
  }

  else
  {
    c.range [0] = texMax / maxV;             c.range [1] = 0.0f;
    c.range [2] = texMax / maxV;             c.range [3] = -static_cast <float> (1 << (frame->depth - 1)) / maxV;
  }

  c.matrix [0] = 2.0f * (1.0f - kr);
  c.matrix [1] = -2.0f * kb * (1.0f - kb) / kg;
  c.matrix [2] = -2.0f * kr * (1.0f - kr) / kg;
  c.matrix [3] = 2.0f * (1.0f - kb);

  // Alpha is full range
  c.alpha [0] = texMax / maxV;
  c.alpha [1] = 0.0f;
  c.alpha [2] = (frame->alphaPlane != nullptr) ? 1.0f : 0.0f;
  c.alpha [3] = (frame->yuvFormat == AVIF_PIXEL_FORMAT_YUV400) ? 1.0f : 0.0f;

  c.size [0] = frame->width;
  c.size [1] = frame->height;
  c.size [2] = 0;
  c.size [3] = 0;

  return true;
}

// A frame of an HDR AVIF image sequence (as libavif decodes it: YUV) made scRGB (half floats) on the CPU, into out, as
//   avif_yuv_hdr_cs.hlsl makes it on the GPU (its constants, _AVIFYUVConstants; chroma sampled bilinearly where each pixel
//     is), its signal quantized to 16 bits (hdr_pixel_s). Spread over the CPU's threads: libavif's own conversion (to
//       half floats) and the HDR one after it took about ten times as long. False if the frame is not one it converts.
static bool
_AVIFFrameToScRGB (const avifImage* frame, uint8_t primaries, bool hlg, DirectX::ScratchImage& out)
{
  avif_yuv_constants_s c = { };

  if (! _AVIFYUVConstants (frame, c) || frame->yuvPlanes [AVIF_CHAN_Y] == nullptr ||
      FAILED (out.Initialize2D (DXGI_FORMAT_R16G16B16A16_FLOAT, frame->width, frame->height, 1, 1)))
    return false;

  const bool     mono    = (frame->yuvFormat == AVIF_PIXEL_FORMAT_YUV400) || frame->yuvPlanes [AVIF_CHAN_U] == nullptr ||
                                                                             frame->yuvPlanes [AVIF_CHAN_V] == nullptr;
  const bool     wide    = (frame->depth > 8);
  const float    texMax  = (wide) ? 65535.0f : 255.0f;
  const uint32_t width   = frame->width,
                 height  = frame->height,
                 cWidth  = (frame->yuvFormat == AVIF_PIXEL_FORMAT_YUV444) ? width  : (width  + 1) / 2,
                 cHeight = (frame->yuvFormat == AVIF_PIXEL_FORMAT_YUV420) ? (height + 1) / 2 : height;

  // A plane's sample (0 to 1 of its 8 or 16 bits, as the shader's textures read)
  auto _Sample = [&](const uint8_t* plane, uint32_t rowBytes, uint32_t x, uint32_t y) -> float
  {
    const uint8_t* row = plane + static_cast <size_t> (y) * rowBytes;

    return (wide) ? static_cast <float> (reinterpret_cast <const uint16_t*> (row) [x]) / texMax
                  : static_cast <float> (row [x]) / texMax;
  };

  // Chroma, sampled bilinearly at the pixel's center (as the shader's sampler: clamped at the edges)
  auto _Chroma = [&](int chan, float fx, float fy) -> float
  {
    const uint8_t* plane    = frame->yuvPlanes   [chan];
    const uint32_t rowBytes = frame->yuvRowBytes [chan];

    fx = std::clamp (fx, 0.0f, static_cast <float> (cWidth  - 1));
    fy = std::clamp (fy, 0.0f, static_cast <float> (cHeight - 1));

    const uint32_t x0 = static_cast <uint32_t> (fx), x1 = std::min (x0 + 1, cWidth  - 1),
                   y0 = static_cast <uint32_t> (fy), y1 = std::min (y0 + 1, cHeight - 1);
    const float    tx = fx - static_cast <float> (x0),
                   ty = fy - static_cast <float> (y0);

    const float top    = _Sample (plane, rowBytes, x0, y0) * (1.0f - tx) + _Sample (plane, rowBytes, x1, y0) * tx,
                bottom = _Sample (plane, rowBytes, x0, y1) * (1.0f - tx) + _Sample (plane, rowBytes, x1, y1) * tx;

    return top * (1.0f - ty) + bottom * ty;
  };

  auto _Code = [](float v) -> uint16_t
  {
    return static_cast <uint16_t> (std::clamp (v, 0.0f, 1.0f) * 65535.0f + 0.5f);
  };

  const DirectX::Image& dst = *out.GetImage (0, 0, 0);
  const hdr_pixel_s     pixel (primaries, hlg);

  _ForRows (height, [&](uint32_t first, uint32_t last)
  {
    for (uint32_t y = first; y < last; y++)
    {
      uint16_t*   row = reinterpret_cast <uint16_t*> (dst.pixels + y * dst.rowPitch);
      const float fy  = (static_cast <float> (y) + 0.5f) * static_cast <float> (cHeight) / static_cast <float> (height) - 0.5f;

      for (uint32_t x = 0; x < width; x++, row += 4)
      {
        const float luma = _Sample (frame->yuvPlanes [AVIF_CHAN_Y], frame->yuvRowBytes [AVIF_CHAN_Y], x, y) * c.range [0] + c.range [1];

        float cb = 0.0f,
              cr = 0.0f;

        if (! mono)
        {
          const float fx = (static_cast <float> (x) + 0.5f) * static_cast <float> (cWidth) / static_cast <float> (width) - 0.5f;

          cb = _Chroma (AVIF_CHAN_U, fx, fy) * c.range [2] + c.range [3];
          cr = _Chroma (AVIF_CHAN_V, fx, fy) * c.range [2] + c.range [3];
        }

        pixel (_Code (luma + c.matrix [0] * cr),
               _Code (luma + c.matrix [1] * cb + c.matrix [2] * cr),
               _Code (luma + c.matrix [3] * cb), row);

        const float a = (frame->alphaPlane != nullptr) ?
          _Sample (frame->alphaPlane, frame->alphaRowBytes, x, y) * c.alpha [0] + c.alpha [1] : 1.0f;

        row [3] = _FloatToHalf (std::clamp (a, 0.0f, 1.0f));
      }
    }
  });

  return true;
}

// Uploads a frame of an AVIF image sequence as libavif decoded it (its planes, as they are), and creates the texture the
//   main thread makes it RGBA in (srv: as sRGB, as _CreateFrameTexture's). Any thread. False if it cannot be done this way
//     (see _AVIFYUVConstants), or the textures could not be made: libavif makes it RGBA then.
//       hdr: an HDR one (PQ, or HLG if hlg; of primaries, a cICP code), made scRGB (half floats) instead.
static bool
_CreateYUVFrame (ID3D11Device* pDevice, const avifImage* frame, anim_yuv_s& yuv, CComPtr <ID3D11ShaderResourceView>& srv,
                 bool hdr = false, uint8_t primaries = 0, bool hlg = false)
{
  avif_yuv_constants_s constants = { };

  if (! _AVIFYUVConstants (frame, constants))
    return false;

  if (hdr)
  {
    const float*             weights = _LuminanceWeights (primaries);
    DirectX::XMFLOAT4X4      m;
    DirectX::XMStoreFloat4x4 (&m, _HDRPrimariesToScRGB (primaries));

    constants.hdr [0] = (hlg) ? 1.0f : 0.0f;
    constants.hdr [1] = weights [0];
    constants.hdr [2] = weights [1];
    constants.hdr [3] = weights [2];

    for (int r = 0; r < 3; r++)
      for (int c = 0; c < 4; c++)
        constants.toScRGB [r][c] = m.m [r][c];
  }

  const DXGI_FORMAT planeFormat = (frame->depth == 8) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM;
  const UINT        width       = frame->width,
                    height      = frame->height;

  // Chroma: half as wide (4:2:0, 4:2:2), and half as tall (4:2:0), rounded up
  const UINT chromaWidth  = (frame->yuvFormat == AVIF_PIXEL_FORMAT_YUV444) ? width  : (width  + 1) / 2,
             chromaHeight = (frame->yuvFormat == AVIF_PIXEL_FORMAT_YUV420) ? (height + 1) / 2 : height;

  auto _Plane = [&](const uint8_t* pixels, uint32_t rowBytes, UINT w, UINT h, CComPtr <ID3D11ShaderResourceView>& view) -> bool
  {
    D3D11_TEXTURE2D_DESC desc = { };
    desc.Width            = w;
    desc.Height           = h;
    desc.MipLevels        = 1;
    desc.ArraySize        = 1;
    desc.Format           = planeFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage            = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

    const D3D11_SUBRESOURCE_DATA data = { pixels, rowBytes, 0 };

    CComPtr <ID3D11Texture2D> pTex;

    return (pixels != nullptr && SUCCEEDED (pDevice->CreateTexture2D (&desc, &data, &pTex.p)) &&
            SUCCEEDED (pDevice->CreateShaderResourceView (pTex.p, nullptr, &view.p)));
  };

  if (! _Plane (frame->yuvPlanes [AVIF_CHAN_Y], frame->yuvRowBytes [AVIF_CHAN_Y], width, height, yuv.planes [0]))
    return false;

  if (frame->yuvFormat != AVIF_PIXEL_FORMAT_YUV400 &&
    (! _Plane (frame->yuvPlanes [AVIF_CHAN_U], frame->yuvRowBytes [AVIF_CHAN_U], chromaWidth, chromaHeight, yuv.planes [1]) ||
     ! _Plane (frame->yuvPlanes [AVIF_CHAN_V], frame->yuvRowBytes [AVIF_CHAN_V], chromaWidth, chromaHeight, yuv.planes [2])))
    return false;

  if (frame->alphaPlane != nullptr && ! _Plane (frame->alphaPlane, frame->alphaRowBytes, width, height, yuv.planes [3]))
    return false;

  // Its constants
  {
    D3D11_BUFFER_DESC desc = { };
    desc.ByteWidth = sizeof (constants);
    desc.Usage     = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    const D3D11_SUBRESOURCE_DATA data = { &constants, 0, 0 };

    if (FAILED (pDevice->CreateBuffer (&desc, &data, &yuv.constants.p)))
      return false;
  }

  // The texture it is made into: written as 8-bit values, read as sRGB (typeless, for its two views); HDR: half floats
  D3D11_TEXTURE2D_DESC desc = { };
  desc.Width            = width;
  desc.Height           = height;
  desc.MipLevels        = 1;
  desc.ArraySize        = 1;
  desc.Format           = (hdr) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_TYPELESS;
  desc.SampleDesc.Count = 1;
  desc.Usage            = D3D11_USAGE_DEFAULT;
  desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

  CComPtr <ID3D11Texture2D> pTex;

  D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = { };
  srvDesc.Format              = (hdr) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  srvDesc.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
  srvDesc.Texture2D.MipLevels = 1;

  D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = { };
  uavDesc.Format              = (hdr) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
  uavDesc.ViewDimension       = D3D11_UAV_DIMENSION_TEXTURE2D;

  if (FAILED (pDevice->CreateTexture2D            (&desc, nullptr, &pTex.p))        ||
      FAILED (pDevice->CreateShaderResourceView   (pTex.p, &srvDesc, &srv.p))       ||
      FAILED (pDevice->CreateUnorderedAccessView  (pTex.p, &uavDesc, &yuv.output.p)))
    return false;

  yuv.width  = width;
  yuv.height = height;
  yuv.hdr    = hdr;
  return true;
}

// Makes the frames waiting for it RGBA (avif_yuv_cs.hlsl), on the immediate context: main thread only. Their textures are
//   drawn after (in the frame being made).
#include <shaders/avif_yuv_cs.h>
#include <shaders/avif_yuv_hdr_cs.h>

static void
_ConvertYUVFrames (std::vector <anim_yuv_s>& pending)
{
  if (pending.empty ( ))
    return;

  // The shader and its sampler: made for the device the frames were made on (made again after a device reset)
  static CComPtr <ID3D11Device>        s_device;
  static CComPtr <ID3D11ComputeShader> s_shader,
                                       s_shaderHDR; // (avif_yuv_hdr_cs.hlsl)
  static CComPtr <ID3D11SamplerState>  s_sampler;

  CComPtr <ID3D11Device> pDevice;
  pending.front ( ).output->GetDevice (&pDevice.p);

  if (pDevice.p != s_device.p)
  {
    s_device  = pDevice;
    s_shader    = nullptr;
    s_shaderHDR = nullptr;
    s_sampler   = nullptr;

    D3D11_SAMPLER_DESC sampler = { };
    sampler.Filter   = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD   = D3D11_FLOAT32_MAX;

    if (FAILED (pDevice->CreateComputeShader (avif_yuv_cs_bytecode,     sizeof (avif_yuv_cs_bytecode),     nullptr, &s_shader.p))    ||
        FAILED (pDevice->CreateComputeShader (avif_yuv_hdr_cs_bytecode, sizeof (avif_yuv_hdr_cs_bytecode), nullptr, &s_shaderHDR.p)) ||
        FAILED (pDevice->CreateSamplerState  (&sampler, &s_sampler.p)))
      PLOG_ERROR << "[Image Processing] Could not create the shader making AVIF frames RGBA";
  }

  CComPtr <ID3D11DeviceContext> pDevCtx;
  pDevice->GetImmediateContext (&pDevCtx.p);

  if (s_shader.p != nullptr && s_shaderHDR.p != nullptr && pDevCtx.p != nullptr)
  {
    pDevCtx->CSSetSamplers (0, 1, &s_sampler.p);

    for (auto& yuv : pending)
    {
      pDevCtx->CSSetShader ((yuv.hdr) ? s_shaderHDR : s_shader, nullptr, 0);

      ID3D11ShaderResourceView* planes [4] = { yuv.planes [0].p, yuv.planes [1].p, yuv.planes [2].p, yuv.planes [3].p };

      pDevCtx->CSSetShaderResources      (0, 4, planes);
      pDevCtx->CSSetConstantBuffers      (0, 1, &yuv.constants.p);
      pDevCtx->CSSetUnorderedAccessViews (0, 1, &yuv.output.p, nullptr);
      pDevCtx->Dispatch                  ((yuv.width + 7) / 8, (yuv.height + 7) / 8, 1);
    }

    // Unbound again: the textures written are drawn next
    ID3D11ShaderResourceView*  noViews [4] = { };
    ID3D11UnorderedAccessView* noUAV       = nullptr;
    ID3D11Buffer*              noBuffer    = nullptr;

    pDevCtx->CSSetShaderResources      (0, 4, noViews);
    pDevCtx->CSSetUnorderedAccessViews (0, 1, &noUAV, nullptr);
    pDevCtx->CSSetConstantBuffers      (0, 1, &noBuffer);
    pDevCtx->CSSetShader               (nullptr, nullptr, 0);
  }

  for (auto& yuv : pending)
    yuv.Release ( );

  pending.clear ( );
}

// The frames of an animated image, decoded by a thread of its own (_StreamAnimation) as they are played (image_anim_s,
//   on the main thread). Everything here is shared by the two, under lock.
struct image_anim_stream_s
{
  std::mutex                                       lock;
  std::condition_variable                          cv;          // Signaled when a frame is decoded, or playback moves on
  std::vector <CComPtr <ID3D11ShaderResourceView>> frames;      // Their textures (null: not decoded, or released)
  std::vector <uint32_t>                           delays;      // How long each shows (microseconds), 0 while not known yet
  size_t                                           count   = 0; // How many frames it has (fewer than scanned if the file breaks off)
  size_t                                           current = 0; // The frame shown (image_anim_s::current)
  size_t                                           ahead   = 0, // Streamed: how many frames are kept after it,
                                                   behind  = 0; //   ... and before it
  bool                                             keepAll = false; // All the frames are kept (not streamed)
  bool                                             stop    = false; // No longer wanted: the thread ends
  bool                                             ended   = false; // The thread has ended
  bool                                             waiting = false; // The main thread waits for a frame: woken once one is decoded
  std::vector <anim_yuv_s>                         pending;         // AVIF frames to be made RGBA on the GPU (by the main
                                                                    //   thread: their textures are in frames already)

  // Whether a frame is kept: streamed, those around the one shown
  bool Keeps (size_t frame) const
  {
    if (keepAll)
      return true;

    const size_t after = (frame + count - current) % count; // How far after the one shown

    return (after <= ahead || after + behind >= count);
  }

  // The frame to decode next (streamed): the first one from the one shown on that is not decoded; SIZE_MAX if all of
  //   those kept after it are
  size_t Wanted (void) const
  {
    for (size_t i = 0; i <= ahead && i < count; i++)
      if (frames [(current + i) % count] == nullptr)
        return (current + i) % count;

    return SIZE_MAX;
  }

  // Pushes the frames no longer kept (once the frame shown moved on) to be released
  void Trim (void)
  {
    for (size_t i = 0; i < frames.size ( ); i++)
      if (frames [i] != nullptr && (i >= count || ! Keeps (i)))
        SKIF_ResourcesToFree.push (frames [i].Detach ( ));
  }
};

// What the thread decoding an animated image's frames works with: the file, and its colors
struct anim_source_s
{
  animated_image_s        image;
  std::shared_ptr <void>  profile;   // Wide gamut: the colors of the file (its frames are made scRGB); null: sRGB
  CComPtr <ID3D11Device>  device;
  bool                    gpuYUV  = false; // AVIF: its frames are made RGBA on the GPU (anim_yuv_s), where they can be

  // JPEG XL: its first frame (scRGB), whose light levels _LoadAnimatedImage measures, and whether its pixels go outside
  //   of sRGB, and above SDR white. Set by the thread decoding the frames, before the first one's texture is handed over.
  DirectX::ScratchImage   first;
  bool                    firstBelowZero = false,
                          firstAboveOne  = false;
};

// Creates a texture (and its view) of a frame as it is (8-bpc ones as sRGB)
static bool
_CreateImageTexture (ID3D11Device* pDevice, const DirectX::Image& img, CComPtr <ID3D11ShaderResourceView>& srv)
{
  DirectX::TexMetadata meta = { };
  meta.width     = img.width;
  meta.height    = img.height;
  meta.depth     = 1;
  meta.arraySize = 1;
  meta.mipLevels = 1;
  meta.format    = img.format;
  meta.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;

  CComPtr <ID3D11Texture2D> pTex2D;

  if (FAILED (DirectX::CreateTextureEx (pDevice, &img, 1, meta, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0,
                                        DirectX::CREATETEX_FORCE_SRGB, (ID3D11Resource **)&pTex2D.p)) || pTex2D.p == nullptr)
    return false;

  D3D11_SHADER_RESOURCE_VIEW_DESC
    srv_desc                           = { };
    srv_desc.Format                    = DXGI_FORMAT_UNKNOWN;
    srv_desc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels       = UINT_MAX;
    srv_desc.Texture2D.MostDetailedMip =  0;

  return SUCCEEDED (pDevice->CreateShaderResourceView (pTex2D.p, &srv_desc, &srv.p)) && srv.p != nullptr;
}

// Creates a texture (and its view) of a frame (RGBA, 8 bpc). sRGB, as the general purpose decoder (WIC) loads 8-bpc
//   images; wide gamut ones (profile): converted to scRGB (half floats), in scratch.
static bool
_CreateFrameTexture (ID3D11Device* pDevice, const uint8_t* canvas, uint32_t width, uint32_t height, cmsHPROFILE profile,
                     std::vector <uint8_t>& scratch, CComPtr <ID3D11ShaderResourceView>& srv)
{
  DirectX::Image img = { };
  img.width          = width;
  img.height         = height;

  if (profile != nullptr)
  {
    img.format   = DXGI_FORMAT_R16G16B16A16_FLOAT;
    img.rowPitch = static_cast <size_t> (width) * 8;
    scratch.resize (img.rowPitch * height);

    if (! _ConvertToScRGB (profile, TYPE_RGBA_8, canvas, static_cast <size_t> (width) * 4, scratch.data ( ), img.rowPitch, width, height))
      return false;

    img.pixels = scratch.data ( );
  }

  else
  {
    img.format   = DXGI_FORMAT_R8G8B8A8_UNORM;
    img.rowPitch = static_cast <size_t> (width) * 4;
    img.pixels   = const_cast <uint8_t*> (canvas);
  }

  img.slicePitch = img.rowPitch * height;

  return _CreateImageTexture (pDevice, img, srv);
}

// The thread decoding an animated image's frames, as long as it is wanted: all of them once (keepAll), or (streamed) the
//   ones after the frame shown, waiting while enough of them are; from the start of the file again each time it loops, or
//     when a frame before the one being decoded is wanted (stepping back). The frames in between are decoded only, as the
//       later ones are drawn onto them.
static void
_StreamAnimation (std::shared_ptr <image_anim_stream_s> s, std::shared_ptr <anim_source_s> source)
{
  SetThreadDescription (GetCurrentThread ( ), L"SKIV_AnimationStream");

  const uint32_t        width  = source->image.width,
                        height = source->image.height;
  std::vector <uint8_t> scratch,
                        avifCanvas; // An AVIF's frame, made RGBA on the CPU
  DirectX::ScratchImage hdrSignal,  // An HDR AVIF's frame as its signal (PQ, HLG),
                        hdrFrame;   //   ... made scRGB

  auto _WakeMainThread = [](void) {
    PostMessage (SKIF_Notify_hWnd, WM_SKIF_IMAGE, SKIV_IMAGE_ANIMATION_FRAME, 0);
  };

  for (size_t pass = 0; ; pass++)
  {
    size_t index   = 0;     // The frame being decoded
    bool   restart = false; // A frame before it is wanted
    bool   failed  = false; // A frame's texture could not be made

    const int decoded = source->image.Decode ([&](const anim_frame_s& decodedFrame, uint32_t delay) -> bool
    {
      const uint8_t*   canvas = decodedFrame.canvas;
      const avifImage* yuv    = decodedFrame.yuv;
      const size_t     frame  = index++;

      std::unique_lock <std::mutex> lock (s->lock);

      // More frames than it was scanned to have
      if (s->stop || frame >= s->count)
        return false;

      s->delays [frame] = delay;

      for (;;)
      {
        if (s->stop)
          return false;

        // Kept from before
        if (s->frames [frame] != nullptr)
          return true;

        if (s->keepAll)
          break;

        const size_t wanted = s->Wanted ( );

        if (wanted == frame)
          break;

        // Enough frames are ready: until playback moves on
        if (wanted == SIZE_MAX)
        {
          s->cv.wait (lock);
          continue;
        }

        // A later one: this one is decoded only
        if (wanted > frame)
          return true;

        // An earlier one: from the start again
        restart = true;
        return false;
      }

      lock.unlock ( );

      CComPtr <ID3D11ShaderResourceView> srv;
      anim_yuv_s                         gpu;

      // An AVIF's frame: made RGBA on the GPU (by the main thread), but for the first one (shown as soon as it is made:
      //   pRawTexSRV), and those the GPU's way does not apply to; otherwise by libavif, on the CPU
      bool made = (yuv != nullptr && source->gpuYUV && ! (pass == 0 && frame == 0) &&
                   _CreateYUVFrame (source->device, yuv, gpu, srv, source->image.hdr, source->image.hdrPrimaries, source->image.hlg));

      if (! made)
      {
        gpu.Release ( );
        srv = nullptr;
      }

      // HDR (AVIF, APNG): made scRGB here, from their signal (PQ or HLG), if the GPU did not make it
      const DirectX::Image* scrgb = decodedFrame.scrgb;

      if (! made && scrgb == nullptr && source->image.hdr && (yuv != nullptr || decodedFrame.canvas16 != nullptr))
      {
        DirectX::Image signal = { };

        // AVIF: straight from YUV (_AVIFFrameToScRGB), or else by way of libavif's conversion to RGB
        if (yuv != nullptr && _AVIFFrameToScRGB (yuv, source->image.hdrPrimaries, source->image.hlg, hdrFrame))
          scrgb = hdrFrame.GetImage (0, 0, 0);

        else if (yuv != nullptr)
        {
          if (_AVIFFrameToSignal (yuv, static_cast <int> (std::clamp (std::thread::hardware_concurrency ( ), 1u, 64u)), hdrSignal))
            signal = *hdrSignal.GetImage (0, 0, 0);
        }

        else
        {
          signal.width      = width;
          signal.height     = height;
          signal.format     = DXGI_FORMAT_R16G16B16A16_UNORM;
          signal.rowPitch   = static_cast <size_t> (width) * 8;
          signal.slicePitch = signal.rowPitch * height;
          signal.pixels     = reinterpret_cast <uint8_t*> (const_cast <uint16_t*> (decodedFrame.canvas16));
        }

        if (scrgb == nullptr && signal.pixels != nullptr && _HDRToScRGB (signal, source->image.hdrPrimaries, source->image.hlg, hdrFrame))
          scrgb = hdrFrame.GetImage (0, 0, 0);
      }

      // The first frame of a JPEG XL or HDR one: kept, to measure its light levels (before its texture is handed over: see below)
      if (pass == 0 && frame == 0 && scrgb != nullptr)
      {
        source->firstBelowZero = decodedFrame.belowZero;
        source->firstAboveOne  = decodedFrame.aboveOne;

        if (FAILED (source->first.InitializeFromImage (*scrgb)))
          source->first.Release ( );
      }

      // A JPEG XL's frame, or an HDR one: scRGB already
      if (! made && scrgb != nullptr)
        made = _CreateImageTexture (source->device, *scrgb, srv);

      // An HDR one that could not be made scRGB
      else if (! made && source->image.hdr)
        made = false;

      else if (! made)
      {
        gpu.Release ( );
        srv = nullptr;

        if (yuv != nullptr)
          canvas = (_AVIFFrameToRGBA (yuv, static_cast <int> (std::clamp (std::thread::hardware_concurrency ( ), 1u, 64u)), avifCanvas))
                 ? avifCanvas.data ( ) : nullptr;

        made = (canvas != nullptr &&
          _CreateFrameTexture (source->device, canvas, width, height, static_cast <cmsHPROFILE> (source->profile.get ( )), scratch, srv));
      }

      lock.lock ( );

      if (! made)
      {
        failed = true;
        return false;
      }

      // No longer kept, if playback moved on meanwhile
      if (s->stop || ! s->Keeps (frame))
      {
        SKIF_ResourcesToFree.push (srv.Detach ( ));
        gpu.Release ( );
      }

      else
      {
        s->frames [frame] = srv;

        if (gpu.output.p != nullptr)
          s->pending.push_back (std::move (gpu));
      }

      s->cv.notify_all ( );

      const bool wake = std::exchange (s->waiting, false);

      lock.unlock ( );

      if (wake)
        _WakeMainThread ( );

      return true;
    });

    std::unique_lock <std::mutex> lock (s->lock);

    if (s->stop)
      break;

    if (failed || decoded < 0)
    {
      PLOG_WARNING << "Animated image: could not " << ((failed) ? "create the texture of frame " : "decode frame ") << index
                   << " (out of video memory?): its frames are no longer decoded";
      break;
    }

    // Fewer frames than it was scanned to have (a GIF that breaks off): those it has
    if (! restart && index < s->count)
    {
      PLOG_INFO << "Animated image has " << index << " frames, not the " << s->count << " it was scanned to have";

      if (index < 2)
        break;

      s->count = index;

      if (s->current >= s->count)
        s->current = 0;

      if (! s->keepAll && s->ahead + s->behind + 1 >= s->count)
        s->keepAll = true;

      s->Trim ( );
    }

    // Everything is decoded
    if (s->keepAll && std::all_of (s->frames.begin ( ), s->frames.begin ( ) + s->count, [](const auto& frame) { return frame != nullptr; }))
      break;
  }

  std::lock_guard <std::mutex> lock (s->lock);

  s->ended = true;
  s->cv.notify_all ( );

  if (std::exchange (s->waiting, false))
    _WakeMainThread ( );
}

#pragma region image_anim_s

image_anim_s::~image_anim_s (void)
{
  if (stream != nullptr)
  {
    std::lock_guard <std::mutex> lock (stream->lock);

    stream->stop = true;
    stream->cv.notify_all ( );
  }
}

void
image_anim_s::release (void)
{
  if (stream != nullptr)
  {
    std::lock_guard <std::mutex> lock (stream->lock);

    stream->stop = true;
    stream->cv.notify_all ( );

    for (auto& frame : stream->frames)
      if (frame.p != nullptr)
        SKIF_ResourcesToFree.push (frame.Detach ( ));

    for (auto& yuv : stream->pending)
      yuv.Release ( );

    stream->pending.clear ( );
  }

  if (shown.p != nullptr)
    SKIF_ResourcesToFree.push (shown.Detach ( ));
}

size_t
image_anim_s::getCount (void) const
{
  if (stream == nullptr)
    return 0;

  std::lock_guard <std::mutex> lock (stream->lock);
  return stream->count;
}

// The clock animations play by: microseconds (frames may last fractions of a millisecond: 1/60 s), never 0
static uint64_t
_AnimationClock (void)
{
  static const LARGE_INTEGER frequency = [](void) { LARGE_INTEGER f = { }; QueryPerformanceFrequency (&f); return f; } ( );

  LARGE_INTEGER counter = { };
  QueryPerformanceCounter (&counter);

  const uint64_t ticks = static_cast <uint64_t> (counter.QuadPart),
                 freq  = static_cast <uint64_t> (frequency.QuadPart);

  return 1 + (ticks / freq) * 1000000 + ((ticks % freq) * 1000000) / freq;
}

uint32_t
image_anim_s::getDelay (size_t frame) const
{
  if (stream == nullptr)
    return 0;

  std::lock_guard <std::mutex> lock (stream->lock);
  return (frame < stream->count) ? stream->delays [frame] : 0;
}

uint64_t
image_anim_s::getDuration (void) const
{
  if (stream == nullptr)
    return 0;

  std::lock_guard <std::mutex> lock (stream->lock);

  uint64_t duration = 0;

  for (size_t i = 0; i < stream->count; i++)
  {
    if (stream->delays [i] == 0)
      return 0;

    duration += stream->delays [i];
  }

  return duration;
}

void
image_anim_s::play (void)
{
  if (! paused)
    return;

  paused  = false;
  shownAt = (shownAt != 0) ? _AnimationClock ( ) - pausedIn : 0;
}

void
image_anim_s::pause (void)
{
  if (paused)
    return;

  paused   = true;
  pausedIn = (shownAt != 0) ? _AnimationClock ( ) - shownAt : 0;
}

void
image_anim_s::step (int frames)
{
  pause ( );

  if (stream == nullptr)
    return;

  std::lock_guard <std::mutex> lock (stream->lock);

  const long long count = static_cast <long long> (stream->count);

  if (count == 0)
    return;

  current  = static_cast <size_t> (((static_cast <long long> (current) + frames) % count + count) % count);
  shownAt  = _AnimationClock ( );
  pausedIn = 0;

  stream->current = current;
  stream->Trim ( );
  stream->cv.notify_all ( );
}


ID3D11ShaderResourceView*
image_anim_s::update (DWORD& nextAt, bool& changed)
{
  nextAt  = 0;
  changed = false;

  if (stream == nullptr)
    return shown.p;

  image_anim_stream_s&         s = *stream;
  std::lock_guard <std::mutex> lock (s.lock);

  // AVIF frames decoded since: made RGBA (on the GPU), before any of them is shown
  _ConvertYUVFrames (s.pending);

  const size_t count = s.count;

  if (count == 0)
    return shown.p;

  const uint64_t now   = _AnimationClock ( );
  bool           moved = false;

  // It has fewer frames than it was scanned to have
  if (current >= count)
  {
    current = 0;
    moved   = true;
  }

  if (! paused)
  {
    // Starts (or waits for its frame)
    if (shownAt == 0 || s.frames [current] == nullptr)
      shownAt = now;

    else for (size_t i = 0; i < count; i++)
    {
      const uint64_t due = shownAt + s.delays [current];

      if (now < due)
        break;

      // Not decoded yet: this one stays until it is
      const size_t next = (current + 1) % count;

      if (s.frames [next] == nullptr)
        break;

      current = next;
      moved   = true;

      // On time: from when it was due, so that frames of fractions of a millisecond keep their pace (1/60 s: 16.67 ms).
      //   Late, as it waited for it: on from now, rather than catching up.
      shownAt = (now - due > 100000) ? now : due;
    }
  }

  if (moved)
  {
    s.current = current;
    s.Trim ( );
    s.cv.notify_all ( );
  }

  // Its texture (the one shown stays until it is decoded). The one shown before may be drawn in this frame still.
  if (s.frames [current] != nullptr && s.frames [current].p != shown.p)
  {
    if (shown.p != nullptr)
      SKIF_ResourcesToFree.push (shown.Detach ( ));

    shown   = s.frames [current];
    changed = true;
  }

  // Woken once the frame waited for is decoded (WM_SKIF_IMAGE)
  const bool ready = (s.frames [current] != nullptr && s.frames [(current + 1) % count] != nullptr);

  if (! ready && ! s.ended)
    s.waiting = true;

  // When the next frame is due, on the main loop's clock (milliseconds, rounded up: never early)
  if (! paused)
  {
    uint64_t due = (s.frames [current] != nullptr) ? shownAt + s.delays [current] : now;

    if (! ready)
      due = std::max (due, now + 100000);

    const uint64_t in = (due > now) ? due - now : 0;

    nextAt = SKIF_Util_timeGetTime1 ( ) + static_cast <DWORD> ((in + 999) / 1000);

    if (nextAt == 0)
      nextAt = 1;
  }

  return shown.p;
}

#pragma endregion

// The light levels and gamut coverage of an image (scRGB: half or 32-bit floats), into image (light_info, colorimetry): of
//   HDR images, and of wide gamut SDR ones (scRGB as well, see color_convert.inl)
static void
_MeasureLight (const DirectX::ScratchImage& img, image_s& image)
{
  using namespace DirectX;

  assert (img.GetMetadata ().format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
          img.GetMetadata ().format == DXGI_FORMAT_R32G32B32A32_FLOAT);

  XMVECTOR vMaxCLL   =   g_XMZero;
  float    fMaxLum   =       0.0f;
  float    fMinLum   = 5240320.0f;
  float    fMaxLum99 =       0.0f;

  auto        luminance_freq = std::make_unique <uint32_t []> (65536);
  ZeroMemory (luminance_freq.get (),     sizeof (uint32_t)  *  65536);

  double dLumAccum = 0.0;
  SKIV_SdrTone::AutoStats autoStats;

  static constexpr float FLT16_MIN = 0.0000000894069671630859375f;

  EvaluateImage ( img.GetImages     (),
                  img.GetImageCount (),
                  img.GetMetadata   (),
  [&](const XMVECTOR* pixels, size_t width, size_t y)
  {
    UNREFERENCED_PARAMETER(y);

    XMVECTOR vColorXYZ;
    XMVECTOR vColorDCIP3;
    XMVECTOR vColor2020;
    XMVECTOR vColorAP1;
    XMVECTOR vColorAP0;
    XMVECTOR v;

    uint32_t xm_test_all = 0x0;

    double dScanlineLum = 0.0;

    for (size_t j = 0; j < width; ++j)
    {
      v = *pixels;

      vMaxCLL =
        XMVectorMax (v, vMaxCLL);

      vColorXYZ =
        XMVector3Transform (v, c_from709toXYZ);

      xm_test_all = 0x0;

      #define FP16_MIN 0.0005f

      if (XMVectorGreaterOrEqualR (&xm_test_all, v, g_XMZero);
          XMComparisonAllTrue     ( xm_test_all) || XMVectorGetY (vColorXYZ) < FP16_MIN)
      {
        image.colorimetry.pixel_counts.rec_709++;
      }

      else
      {
        vColorDCIP3 =
          XMVector3Transform (v, c_from709toDCIP3);

        if (XMVectorGreaterOrEqualR (&xm_test_all, vColorDCIP3, g_XMZero);
            XMComparisonAnyFalse    ( xm_test_all))
        {
          vColor2020 =
            XMVector3Transform (v, c_from709to2020);

          if (XMVectorGreaterOrEqualR (&xm_test_all, vColor2020, g_XMZero);
              XMComparisonAnyFalse    ( xm_test_all))
          {
            vColorAP1 =
              XMVector3Transform (v, c_from709toAP1);

            if (XMVectorGreaterOrEqualR (&xm_test_all, vColorAP1, g_XMZero);
                XMComparisonAnyFalse    ( xm_test_all))
            {
              vColorAP0 =
                XMVector3Transform (v, c_from709toAP0);

              if (XMVectorGreaterOrEqualR (&xm_test_all, vColorAP0, g_XMZero);
                  XMComparisonAnyFalse    ( xm_test_all))
              {
                image.colorimetry.pixel_counts.undefined++;
              }

              else
              {
                image.colorimetry.pixel_counts.ap0++;
              }
            }

            else
            {
              image.colorimetry.pixel_counts.ap1++;
            }
          }

          else
          {
            image.colorimetry.pixel_counts.rec_2020++;
          }
        }

        else
        {
          image.colorimetry.pixel_counts.dci_p3++;
        }
      }

      image.colorimetry.pixel_counts.total++;

      const float fLum =
        XMVectorGetY (vColorXYZ);

      fMaxLum =
        std::max (fMaxLum, fLum);
      fMinLum =
        std::min (fMinLum, fLum);

      if (image.is_hdr)
        autoStats.Add (fLum, XMVectorGetW (v));

      dScanlineLum +=
        std::max (0.0, static_cast <double> (fLum));

      pixels++;
    }

    dLumAccum +=
      (dScanlineLum / static_cast <float> (width));
  } );

  float fMaxLumActual =           fMaxLum;
  float fMinLumActual = std::max (fMinLum, 0.0f);

  // 0 nits - 10k nits (appropriate for screencap, but not HDR photography)
  fMinLum = std::clamp (fMinLum, 0.0f,    125.0f);
  fMaxLum = std::clamp (fMaxLum, fMinLum, 125.0f);

  // A flat image falls into the first bin, including when it is completely black.
  const float fLumRange = fMaxLum - fMinLum;
  const float binWidth = fLumRange / 65536.0f;

  EvaluateImage ( img.GetImages     (),
                  img.GetImageCount (),
                  img.GetMetadata   (),
  [&](const XMVECTOR* pixels, size_t width, size_t y)
  {
    UNREFERENCED_PARAMETER(y);

    for (size_t j = 0; j < width; ++j)
    {
      XMVECTOR v = *pixels++;

      v =
        XMVectorMax (g_XMZero, XMVector3Transform (v, c_from709toXYZ));

      const float luminance = std::min (fMaxLum, std::max (fMinLum, XMVectorGetY (v)));
      const int bin = binWidth > 0.0f ? static_cast<int> (std::round ( (luminance - fMinLum) / binWidth )) : 0;
      ++luminance_freq [std::min (bin, 65535)];
    }
  });

        double percent  = 100.0;
  const double img_size = (double)img.GetMetadata ().width *
                          (double)img.GetMetadata ().height;

  for (auto i = 65535; i >= 0; --i)
  {
    percent -=
      100.0 * ((double)luminance_freq [i] / img_size);

    if (percent <= 99.94)
    {
      PLOG_INFO << "99.94th percentile luminance: " <<
        80.0f * (fMinLum + (fLumRange * ((float)i / 65536.0f)))
                                                    << " nits";

      fMaxLum99 =
          fMinLum + (fLumRange * ((float)i / 65536.0f));

      break;
    }
  }

  const float fMaxCLL =
    std::max ({
      XMVectorGetX (vMaxCLL),
      XMVectorGetY (vMaxCLL),
      XMVectorGetZ (vMaxCLL)
    });

  XMVECTOR vMaxCLLReplicated =
    XMVectorReplicate (fMaxCLL);

  char cMaxChannel =
    fMaxCLL == XMVectorGetX (vMaxCLL) ? 'R' :
    fMaxCLL == XMVectorGetY (vMaxCLL) ? 'G' :
    fMaxCLL == XMVectorGetZ (vMaxCLL) ? 'B' :
                                        'X';

  // Use the maximum luminance if for some reason the percentile calc failed
  if (fMaxLum99 <= 0.01f)
      fMaxLum99  = fMaxLum;

  image.light_info.auto_tone    = autoStats.Curve ();
  image.light_info.max_cll      = fMaxCLL;
  image.light_info.max_cll_name = cMaxChannel;
  image.light_info.max_nits     = std::max (0.0f, fMaxLumActual * 80.0f); // scRGB
  image.light_info.min_nits     = std::max (0.0f, fMinLumActual * 80.0f); // scRGB
  image.light_info.p99_nits     = std::max (0.0f, fMaxLum99     * 80.0f); // scRGB

  // We use the sum of averages per-scanline to help avoid overflow
  image.light_info.avg_nits     = static_cast <float> (80.0 *
    (dLumAccum / static_cast <double> (img.GetMetadata ().height)));
}

// Loads an animated image (APNG, GIF, WebP, AVIF, JPEG XL) into image: starts the thread decoding its frames (_StreamAnimation),
//   and waits for the first one (pRawTexSRV). wanted (if set) is asked while it waits, and stops it once it returns
//     false. False if it is not animated, cannot be decoded, is too large, or was stopped: it is then loaded as a still image.
static bool
_LoadAnimatedImage (image_s& image, const std::function <bool (void)>& wanted)
{
  const DWORD pre = SKIF_Util_timeGetTime1 ( );

  auto source = std::make_shared <anim_source_s> ( );

  if (! _OpenAnimatedImage (image.file_info.path, source->image))
    return false;

  // AVIF, JPEG XL: their colors come from libavif and libjxl (the other formats' were read from the file by _ReadColorSource)
  if (source->image.isAVIF || source->image.isJXL)
    image.color_source = source->image.color;

  // AVIF, APNG: HDR if their transfer is PQ or HLG (by their cICP, or ICC profile): their frames are made scRGB from it
  if (source->image.isAVIF || ! (source->image.isJXL || source->image.isGIF || source->image.isWebP))
    source->image.hdr = _HDRTransfer (image.color_source, source->image.hdrPrimaries, source->image.hlg);

  const uint32_t width  = source->image.width,
                 height = source->image.height,
                 count  = source->image.count;

  source->device = SKIF_D3D11_GetDevice ( );

  if (source->device == nullptr)
    return false;

  // The video memory Windows says is left for SKIV
  double available = DBL_MAX;

  if (CComQIPtr <IDXGIDevice> pDXGIDevice (source->device.p); pDXGIDevice.p != nullptr)
  {
    CComPtr <IDXGIAdapter> pAdapter;

    if (SUCCEEDED (pDXGIDevice->GetAdapter (&pAdapter.p)))
    {
      DXGI_QUERY_VIDEO_MEMORY_INFO info = { };

      if (CComQIPtr <IDXGIAdapter3> pAdapter3 (pAdapter.p);
          pAdapter3.p != nullptr && SUCCEEDED (pAdapter3->QueryVideoMemoryInfo (0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.Budget > 0)
        available = (info.Budget > info.CurrentUsage) ? static_cast <double> (info.Budget - info.CurrentUsage) : 0.0;
    }
  }

  // Colors that are not sRGB (wide gamut, see color_convert.inl): frames of scRGB (half floats). JPEG XL: its frames
  //   are made scRGB as they are decoded (_DecodeJXL), HDR or not; HDR ones from their signal (_HDRToScRGB).
  if (cmsHPROFILE profile = (source->image.isJXL || source->image.hdr) ? nullptr : _CreateSourceProfile (image.color_source);
      profile != nullptr)
    source->profile.reset (profile, &cmsCloseProfile);

  const bool   wide       = (source->profile != nullptr || source->image.isJXL || source->image.hdr);
  const size_t frameBytes = // Textures take whole pages of 64 KB
    ((static_cast <size_t> (width) * height * ((wide) ? 8 : 4)) + 0xFFFF) & ~static_cast <size_t> (0xFFFF);

  // AVIF frames of sRGB (or Rec. 709) colors: made RGBA on the GPU (anim_yuv_s), by a compute shader writing 8-bit RGBA
  //   (Direct3D 11 hardware); HDR ones (PQ, HLG) too, made scRGB (half floats) by its HDR variant. Wide gamut SDR ones are
  //     converted on the CPU, as before.
  source->gpuYUV = (source->image.isAVIF && (! wide || source->image.hdr) && source->device->GetFeatureLevel ( ) >= D3D_FEATURE_LEVEL_11_0);

  auto stream = std::make_shared <image_anim_stream_s> ( );
  stream->count   = count;
  stream->keepAll = (static_cast <double> (frameBytes) * count <= std::min (s_animKeepBudget, available * 0.5));
  stream->frames.resize (count);
  stream->delays.resize (count, 0);

  size_t window = count;

  if (! stream->keepAll)
  {
    window = std::clamp (static_cast <size_t> (s_animStreamBudget / frameBytes), s_animMinWindow, s_animMaxWindow);

    if (window >= count)
    {
      stream->keepAll = true;
      window          = count;
    }

    else if (static_cast <double> (frameBytes) * window > available * 0.75)
    {
      PLOG_WARNING << "Animated image is too large to play (" << width << "x" << height << ", " << static_cast <int> (available / (1024 * 1024))
                   << " MB of video memory to spare): showing its first frame";
      return false;
    }

    else
    {
      stream->behind = std::max (window / 4, size_t (1));
      stream->ahead  = window - stream->behind - 1;
    }
  }

  PLOG_INFO_IF (wide) << "[Image Processing] The animated image's colors (" << _DescribeColorSource (image.color_source)
                      << ") are converted to scRGB";

  // (Whether a JPEG XL is HDR is known once its first frame is decoded: see below)

  std::thread (_StreamAnimation, stream, source).detach ( );

  // Its first frame
  CComPtr <ID3D11ShaderResourceView> first;
  {
    std::unique_lock <std::mutex> lock (stream->lock);

    while (stream->frames [0] == nullptr && ! stream->ended)
    {
      stream->cv.wait_for (lock, std::chrono::milliseconds (50));

      if (wanted && stream->frames [0] == nullptr && ! stream->ended)
      {
        lock.unlock ( );
        const bool stillWanted = wanted ( );
        lock.lock ( );

        if (! stillWanted)
        {
          stream->stop = true;
          stream->cv.notify_all ( );
          return false;
        }
      }
    }

    if (stream->frames [0] == nullptr)
    {
      stream->stop = true;
      PLOG_WARNING << "Could not load the animated image, as its first frame could not be decoded: loading it as a still image";
      return false;
    }

    first = stream->frames [0];
  }

  auto anim = std::make_shared <image_anim_s> ( );
  anim->resolution = ImVec2 (static_cast <float> (width), static_cast <float> (height));
  anim->wide       = wide;
  anim->wideGamut  = (source->profile != nullptr); // (JPEG XL: by its first frame, below)
  anim->streamed   = ! stream->keepAll;
  anim->window     = window;
  anim->frameBytes = frameBytes;
  anim->shown      = first;
  anim->stream     = stream;

  image.anim         = anim;
  image.pRawTexSRV   = first; // A reference of its own
  image.uv0          = ImVec2 (0, 0);
  image.uv1          = ImVec2 (1, 1);
  image.width        = static_cast <float> (width);
  image.height       = static_cast <float> (height);
  image.bpc          = 8;
  image.channels     = 4;
  image.is_hdr       = false;
  image.is_wcg       = false; // Wide gamut frames (anim->wide) have no gamut coverage
  image.light_info   = { };
  image.colorimetry  = { };

  // JPEG XL: HDR if it says so, or its first frame goes above SDR white (as a still one is, _JXLDynamicRange), shown as
  //   HDR images are; its light levels (and tone mapping) are those of its first frame. The thread decoding the frames
  //     no longer touches source->first once the first frame's texture was handed over (above).
  //       AVIF, APNG: HDR by their transfer (PQ, HLG).
  if (source->image.isJXL || source->image.hdr)
  {
    const dynamic_range_s range = (source->image.isJXL) ?
      _JXLDynamicRange (image.color_source, source->image.intensity_target,
                        source->firstBelowZero && _NeedsColorConversion (image.color_source), source->firstAboveOne)
                                                        : dynamic_range_s { .hdr = true };

    if (source->image.isJXL)
    {
      image.bpc            = static_cast <int> (source->image.bpc);
      image.channels       = static_cast <int> (source->image.channels);
    }

    else
      image.bpc            = static_cast <int> (source->image.bpc);

    image.is_hdr           = range.hdr;
    image.light_info.isHDR = range.hdr;
    anim->wideGamut        = range.wcg; // (JPEG XL: SDR, its first frame going outside of sRGB)

    if (range.hdr && source->first.GetImageCount ( ) > 0)
      _MeasureLight (source->first, image);

    source->first.Release ( );

    PLOG_INFO << "[Image Processing] The animated image is " << ((range.hdr) ? "HDR" : "SDR")
              << ((range.hdr) ? ": its light levels are those of its first frame" : "");
  }

  DWORD post = SKIF_Util_timeGetTime1 ( );
  PLOG_INFO << "[Image Processing] Loaded an animated image (" << count << " frames, " << width << "x" << height << ") in " << (post - pre)
            << " ms: " << ((anim->streamed) ? "streamed, at most " : "all ") << window << " frames ("
            << ((frameBytes * window) / (1024 * 1024)) << " MB) are kept at a time"
            << ((source->gpuYUV) ? "; its frames are made RGBA on the GPU" : "");

  return true;
}

#pragma endregion

// The ICC profile or Exif color space WIC finds in a file (TIFF, HEIF, JPEG XR: formats color_source.inl does not read itself)
static void
_ReadColorSourceWIC (const std::wstring& path, color_source_s& out)
{
  bool                iswic2  = false;
  IWICImagingFactory* factory = DirectX::GetWICFactory (iswic2);

  CComPtr <IWICBitmapDecoder>     decoder;
  CComPtr <IWICBitmapFrameDecode> frame;
  UINT                            count = 0;

  if (factory == nullptr ||
      FAILED (factory->CreateDecoderFromFilename (path.c_str (), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder.p)) ||
      FAILED (decoder->GetFrame (0, &frame.p)) ||
      FAILED (frame->GetColorContexts (0, nullptr, &count)) || count == 0)
    return;

  std::vector <CComPtr <IWICColorContext>> contexts (count);
  std::vector <IWICColorContext*>          raw      (count);

  for (UINT i = 0; i < count; i++)
  {
    if (FAILED (factory->CreateColorContext (&contexts [i].p)))
      return;

    raw [i] = contexts [i].p;
  }

  if (FAILED (frame->GetColorContexts (count, raw.data (), &count)))
    return;

  out.origin = "WIC";

  for (UINT i = 0; i < count; i++)
  {
    WICColorContextType type = WICColorContextUninitialized;

    if (FAILED (raw [i]->GetType (&type)))
      continue;

    if (type == WICColorContextProfile && out.icc.empty ())
    {
      UINT bytes = 0;

      if (SUCCEEDED (raw [i]->GetProfileBytes (0, nullptr, &bytes)) && bytes > 0)
      {
        std::vector <BYTE> icc (bytes);

        if (SUCCEEDED (raw [i]->GetProfileBytes (bytes, icc.data (), &bytes)))
          _SetICC (out, icc.data (), bytes);
      }
    }

    else if (type == WICColorContextExifColorSpace)
    {
      UINT value = 0;

      if (SUCCEEDED (raw [i]->GetExifColorSpace (&value)))
        out.exif_color_space = static_cast <uint16_t> (value);
    }
  }
}

// How the file describes its colors: read from the file itself (AVIF and JPEG XL: by their decoders, below). Shown in the
//   details panel; nothing uses it to convert colors yet.
//   readFile: the file in memory (read once, and decoded from after), fileSize long.
static void
_ReadColorSource (image_s& image, const FileSignature* image_sig, const std::function <const uint8_t* (void)>& readFile, size_t fileSize)
{
  image.color_source = { };

  if (image_sig == nullptr)
    return;

  const std::wstring& mime = image_sig->mime_type;

  if (mime == L"image/png" || mime == L"image/jpeg" || mime == L"image/webp")
  {
    const uint8_t* file = readFile ( );

    if (file == nullptr)
      return;

    if      (mime == L"image/png")  _ReadColorSourcePNG  (file, fileSize, image.color_source);
    else if (mime == L"image/jpeg") _ReadColorSourceJPEG (file, fileSize, image.color_source);
    else                            _ReadColorSourceWebP (file, fileSize, image.color_source);
  }

  else if (mime == L"image/tiff" || mime == L"image/heif" || mime == L"image/heic" || mime == L"image/vnd.ms-photo")
    _ReadColorSourceWIC (image.file_info.path, image.color_source);

  else if (mime == L"image/x-exr")
    image.color_source.format_defined = "Linear, Rec. 709 (OpenEXR)";

  else if (mime == L"image/vnd.radiance")
    image.color_source.format_defined = "Linear (Radiance HDR)";

  else if (mime == L"image/vnd-ms.dds")
    image.color_source.format_defined = "Set by the texture format (DDS)";
}

// A thumbnail of the image: its first image (the top mip level), decompressed if it is block compressed, scaled down to
//   fit size pixels each way (never up).
static bool
_MakeThumbnail (const DirectX::ScratchImage& from, size_t size, DirectX::ScratchImage& to)
{
  const DirectX::Image* src = from.GetImage (0, 0, 0);

  if (src == nullptr || size == 0 || src->width == 0 || src->height == 0)
    return false;

  DirectX::ScratchImage decompressed;

  if (DirectX::IsCompressed (src->format))
  {
    if (FAILED (DirectX::Decompress (*src, DXGI_FORMAT_UNKNOWN, decompressed)))
      return false;

    src = decompressed.GetImage (0, 0, 0);
  }

  const double scale  = std::min (1.0, static_cast <double> (size) / static_cast <double> (std::max (src->width, src->height)));
  const size_t width  = std::max (static_cast <size_t> (std::round (static_cast <double> (src->width)  * scale)), size_t (1)),
               height = std::max (static_cast <size_t> (std::round (static_cast <double> (src->height) * scale)), size_t (1));

  if (width == src->width && height == src->height)
    return SUCCEEDED (to.InitializeFromImage (*src));

  // WIC's Fant filter is much quicker; DirectXTex's own triangle filter for the formats WIC cannot scale (sRGB ones)
  if (SUCCEEDED (DirectX::Resize (*src, width, height, DirectX::TEX_FILTER_FANT | DirectX::TEX_FILTER_FORCE_WIC, to)))
    return true;

  return SUCCEEDED (DirectX::Resize (*src, width, height, DirectX::TEX_FILTER_TRIANGLE | DirectX::TEX_FILTER_FORCE_NON_WIC, to));
}

// A thumbnail of an image WIC decodes (a JPEG): decoded scaled down to fit size pixels each way, as RGBA (8 bpc). Much
//   quicker than decoding it at its full size: WIC's scaler has the JPEG decoder decode it at a fraction of its size
//     (IWICBitmapSourceTransform). Its colors are as the decoder gives them (they are converted after, as any image's).
//       Fails for an image no larger than that (it is decoded as usual).
static HRESULT
_LoadScaledFromWICMemory (const void* data, size_t size, size_t maxSize, DirectX::TexMetadata& meta, DirectX::ScratchImage& img,
                          ImVec2& sourceSize)
{
  bool                iswic2  = false;
  IWICImagingFactory* factory = DirectX::GetWICFactory (iswic2);

  if (factory == nullptr || data == nullptr || size == 0 || size > MAXDWORD || maxSize == 0)
    return E_INVALIDARG;

  CComPtr <IWICStream>            stream;
  CComPtr <IWICBitmapDecoder>     decoder;
  CComPtr <IWICBitmapFrameDecode> frame;
  CComPtr <IWICBitmapScaler>      scaler;
  CComPtr <IWICFormatConverter>   converter;
  HRESULT                         hr;

  if (FAILED (hr = factory->CreateStream (&stream.p)) ||
      FAILED (hr = stream->InitializeFromMemory (static_cast <BYTE*> (const_cast <void*> (data)), static_cast <DWORD> (size))) ||
      FAILED (hr = factory->CreateDecoderFromStream (stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder.p)) ||
      FAILED (hr = decoder->GetFrame (0, &frame.p)))
    return hr;

  UINT width = 0, height = 0;

  if (FAILED (hr = frame->GetSize (&width, &height)) || width == 0 || height == 0)
    return FAILED (hr) ? hr : E_FAIL;

  sourceSize = ImVec2 (static_cast <float> (width), static_cast <float> (height)); // (The image's own size)

  if (std::max (width, height) <= maxSize)
    return E_FAIL;

  const double scale     = static_cast <double> (maxSize) / static_cast <double> (std::max (width, height));
  const UINT   outWidth  = std::max (static_cast <UINT> (std::round (width  * scale)), 1u),
               outHeight = std::max (static_cast <UINT> (std::round (height * scale)), 1u);

  if (FAILED (hr = factory->CreateBitmapScaler (&scaler.p)) ||
      FAILED (hr = scaler->Initialize (frame, outWidth, outHeight, WICBitmapInterpolationModeFant)) ||
      FAILED (hr = factory->CreateFormatConverter (&converter.p)) ||
      FAILED (hr = converter->Initialize (scaler, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut)) ||
      FAILED (hr = img.Initialize2D (DXGI_FORMAT_R8G8B8A8_UNORM, outWidth, outHeight, 1, 1)))
    return hr;

  const DirectX::Image* out = img.GetImage (0, 0, 0);

  if (FAILED (hr = converter->CopyPixels (nullptr, static_cast <UINT> (out->rowPitch), static_cast <UINT> (out->slicePitch), out->pixels)))
  {
    img.Release ( );
    return hr;
  }

  meta = img.GetMetadata ( );
  return S_OK;
}

// Converts CMYK pixels (4 bytes each, inverted as Adobe stores them) into sRGB (RGBA, 8 bpc, opaque) by the file's CMYK
//   profile (icc), or else Windows' default one (RSWOP.icm, U.S. Web Coated SWOP), as WIC does; the simple way if neither
//     can be used. out may be in.
static void
_ConvertCMYKToSRGB (const std::vector <uint8_t>& icc, const uint8_t* in, uint8_t* out, size_t pixels)
{
  cmsHPROFILE source = nullptr;

  if (icc.size ( ) >= 132)
  {
    source = cmsOpenProfileFromMem (icc.data ( ), static_cast <cmsUInt32Number> (icc.size ( )));

    if (source != nullptr && cmsGetColorSpace (source) != cmsSigCmykData)
    {
      cmsCloseProfile (source);
      source = nullptr;
    }
  }

  if (source == nullptr)
  {
    wchar_t wszProfile [MAX_PATH] = { };

    if (GetSystemDirectoryW (wszProfile, MAX_PATH) != 0 && wcscat_s (wszProfile, L"\\spool\\drivers\\color\\RSWOP.icm") == 0)
      source = cmsOpenProfileFromFile (SK_WideCharToUTF8 (wszProfile).c_str ( ), "r");
  }

  cmsHPROFILE   srgb      = (source != nullptr) ? cmsCreate_sRGBProfile ( ) : nullptr;
  cmsHTRANSFORM transform = (srgb   != nullptr) ? cmsCreateTransform (source, TYPE_CMYK_8_REV, srgb, TYPE_RGBA_8, INTENT_PERCEPTUAL, cmsFLAGS_NOCACHE)
                                                : nullptr;

  if (srgb   != nullptr) cmsCloseProfile (srgb);
  if (source != nullptr) cmsCloseProfile (source);

  // In rows of 4096 pixels, spread over the CPU's threads. Each row converted into a buffer of its own first, as the
  //   transform may not work in place.
  const size_t   chunk  = 4096;
  const uint32_t chunks = static_cast <uint32_t> ((pixels + chunk - 1) / chunk);

  _ForRows (chunks, [&] (uint32_t first, uint32_t last)
  {
    std::vector <uint8_t> rgba (chunk * 4);

    for (uint32_t c = first; c < last; c++)
    {
      const size_t   start = static_cast <size_t> (c) * chunk,
                     count = std::min (chunk, pixels - start);
      const uint8_t* src   = in + start * 4;

      if (transform != nullptr)
        cmsDoTransform (transform, src, rgba.data ( ), static_cast <cmsUInt32Number> (count));

      else for (size_t i = 0; i < count; i++)
      {
        // Ink amounts are 255 less these: as stb_image does it
        auto _Blinn = [](int x, int y) -> uint8_t { const int t = x * y + 128; return static_cast <uint8_t> ((t + (t >> 8)) >> 8); };

        rgba [i * 4 + 0] = _Blinn (src [i * 4 + 0], src [i * 4 + 3]);
        rgba [i * 4 + 1] = _Blinn (src [i * 4 + 1], src [i * 4 + 3]);
        rgba [i * 4 + 2] = _Blinn (src [i * 4 + 2], src [i * 4 + 3]);
      }

      for (size_t i = 0; i < count; i++)
        rgba [i * 4 + 3] = 255;

      memcpy (out + start * 4, rgba.data ( ), count * 4);
    }
  });

  if (transform != nullptr)
    cmsDeleteTransform (transform);
}

// Previews (SKIV_DecodeRequest::previewOnly) are made of images at least this large: smaller ones load quickly enough
static constexpr size_t s_previewMinPixels = 8 * 1000 * 1000;

// A progressive JPEG at an eighth of its size, quickly: its first scans (_DecodeJPEGDC), as RGBA (8 bpc; its colors as
//   the file has them, converted after as any image's). minSize: a thumbnail's size, which it must be at least (larger
//     ones are scaled down after); 0: a preview, of an image of at least s_previewMinPixels.
static HRESULT
_LoadJPEGPreview (const uint8_t* data, size_t size, size_t minSize, const color_source_s& colors, DirectX::TexMetadata& meta,
                  DirectX::ScratchImage& img, ImVec2& sourceSize)
{
  std::vector <uint8_t> rgba;
  uint32_t width = 0, height = 0, outWidth = 0, outHeight = 0;
  bool     cmyk  = true;

  if (! _DecodeJPEGDC (data, size, rgba, width, height, outWidth, outHeight, cmyk))
    return E_FAIL;

  if ((minSize != 0 && std::max (outWidth, outHeight) < minSize) ||
      (minSize == 0 && static_cast <size_t> (width) * height < s_previewMinPixels))
    return E_FAIL;

  // CMYK: as the image will be (see _LoadProgressiveJPEG)
  if (cmyk)
    _ConvertCMYKToSRGB (colors.icc, rgba.data ( ), rgba.data ( ), static_cast <size_t> (outWidth) * outHeight);

  HRESULT hr;

  if (FAILED (hr = img.Initialize2D (DXGI_FORMAT_R8G8B8A8_UNORM, outWidth, outHeight, 1, 1)))
    return hr;

  const DirectX::Image* out = img.GetImage (0, 0, 0);

  for (uint32_t y = 0; y < outHeight; y++)
    memcpy (out->pixels + y * out->rowPitch, rgba.data ( ) + static_cast <size_t> (y) * outWidth * 4, static_cast <size_t> (outWidth) * 4);

  sourceSize = ImVec2 (static_cast <float> (width), static_cast <float> (height));
  meta       = img.GetMetadata ( );
  return S_OK;
}

// A progressive JPEG in full, by stb_image (as RGBA, 8 bpc; CMYK and YCCK by their profile, as WIC does: see
//   _ConvertCMYKToSRGB). In 32-bit builds (large address aware: 4 GB), only if what it takes meanwhile (its coefficients,
//     and the image twice) is at most 1.5 GB, about what WIC takes for it (which decodes it otherwise).
static HRESULT
_LoadProgressiveJPEG (const uint8_t* data, size_t size, const color_source_s& colors, DirectX::TexMetadata& meta,
                      DirectX::ScratchImage& img)
{
  if (size > INT_MAX)
    return E_INVALIDARG;

  int width = 0, height = 0, channels = 0;

  if (! stbi_info_from_memory (data, static_cast <int> (size), &width, &height, &channels))
    return E_FAIL;

#ifndef _WIN64
  if (static_cast <double> (width) * height * (channels * 2 + 8) > 1536.0 * 1024 * 1024)
    return E_OUTOFMEMORY;
#endif

  const DWORD start = SKIF_Util_timeGetTime1 ( );

  SKIV_STBI_RawCMYK = true;

  stbi_uc*   pixels = stbi_load_from_memory (data, static_cast <int> (size), &width, &height, &channels, 4);
  const bool cmyk   = std::exchange (SKIV_STBI_RawCMYK, false);

  if (pixels == nullptr)
  {
    PLOG_INFO << "[Image Processing] stb_image could not decode the progressive JPEG (" << stbi_failure_reason ( ) << "): WIC decodes it";
    return E_FAIL;
  }

  if (cmyk)
    _ConvertCMYKToSRGB (colors.icc, pixels, pixels, static_cast <size_t> (width) * height);

  HRESULT hr = img.Initialize2D (DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 1);

  if (SUCCEEDED (hr))
  {
    const DirectX::Image* out = img.GetImage (0, 0, 0);

    for (int y = 0; y < height; y++)
      memcpy (out->pixels + y * out->rowPitch, pixels + static_cast <size_t> (y) * width * 4, static_cast <size_t> (width) * 4);

    meta = img.GetMetadata ( );

    PLOG_INFO << "[Image Processing] Decoded a progressive JPEG (" << width << "x" << height << ((cmyk) ? ", CMYK" : "")
              << ") with stb_image in " << (SKIF_Util_timeGetTime1 ( ) - start) << " ms";
  }

  stbi_image_free (pixels);
  return hr;
}

// A thumbnail's mipmaps (into mipmapped, false if they could not be made): it is drawn at a fraction of its size (the
//   carousel's tiles, with a sampler that takes them), which they keep from aliasing. DirectXTex's own linear filter if
//     WIC's cannot do the format (sRGB ones).
static bool
_MipmapThumbnail (const DirectX::ScratchImage& img, DirectX::ScratchImage& mipmapped)
{
  return (img.GetMetadata ( ).mipLevels == 1 && img.GetImage (0, 0, 0) != nullptr &&
          (SUCCEEDED (DirectX::GenerateMipMaps (*img.GetImage (0, 0, 0), DirectX::TEX_FILTER_DEFAULT, 0, mipmapped)) ||
           SUCCEEDED (DirectX::GenerateMipMaps (*img.GetImage (0, 0, 0), DirectX::TEX_FILTER_LINEAR | DirectX::TEX_FILTER_FORCE_NON_WIC, 0, mipmapped))));
}

// The thumbnail's texture (and its view), into image (pRawTexSRV, width, height). With mipmaps: it is drawn at a fraction
//   of its size (the carousel's tiles, with a sampler that takes them), which they keep from aliasing.
static bool
_CreateThumbnailTexture (ID3D11Device* pDevice, const DirectX::ScratchImage& img, image_s& image)
{
  CComPtr <ID3D11Texture2D> pTex2D;

  DirectX::ScratchImage        mipmapped;
  const DirectX::ScratchImage* pImg = (_MipmapThumbnail (img, mipmapped)) ? &mipmapped : &img;

  if (FAILED (DirectX::CreateTexture (pDevice, pImg->GetImages ( ), pImg->GetImageCount ( ), pImg->GetMetadata ( ),
                                      (ID3D11Resource **)&pTex2D.p)) || pTex2D.p == nullptr)
    return false;

  D3D11_SHADER_RESOURCE_VIEW_DESC
    srv_desc                           = { };
    srv_desc.Format                    = DXGI_FORMAT_UNKNOWN;
    srv_desc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels       = UINT_MAX;
    srv_desc.Texture2D.MostDetailedMip =  0;

  if (FAILED (pDevice->CreateShaderResourceView (pTex2D.p, &srv_desc, &image.pRawTexSRV.p)) || image.pRawTexSRV.p == nullptr)
    return false;

  image.width  = static_cast <float> (img.GetMetadata ( ).width);
  image.height = static_cast <float> (img.GetMetadata ( ).height);
  return true;
}

static bool
_DecodeImage (image_s& image, const SKIV_DecodeRequest& request, std::vector <ImGuiToast>& notices, image_s* thumbnail)
{
  const std::function <bool (void)>& wanted = request.wanted;

  // (The thread's priority is the caller's: the image store sets its workers', by whether their images are waited for)


  CComPtr <ID3D11Texture2D> pRawTex2D;
  CComPtr <ID3D11Texture2D> pGamutCoverageTex2D;
  DirectX::TexMetadata        meta      = { };
  DirectX::ScratchImage        img      = { };
  DirectX::ScratchImage        img_srgb = { };

  bool succeeded = false;
  bool converted = false;

  DWORD pre = SKIF_Util_timeGetTime1 ();

  if (image.file_info.path.empty ())
    return false;

  const std::filesystem::path
    imagePath (image.file_info.path.data ());

  std::wstring ext   = SKIF_Util_ToLowerW (imagePath.extension ().wstring ());
  std::string szPath = SK_WideCharToUTF8  (image.file_info.path);

  ImageDecoder decoder = ImageDecoder_None;

  if (ext == L".tga")
    decoder = SKIV_DEFAULT_GENERAL_PURPOSE_DECODER;

        FILE*          pImageFile = nullptr;
  const FileSignature* image_sig  = nullptr;

  if (decoder == ImageDecoder_None)
  {
    static size_t
        maxLength  = 0;
    if (maxLength == 0)
    {
      for (auto& type : supported_formats)
        if (type.signature.size () > maxLength)
          maxLength = type.signature.size ();
    }

    pImageFile =
      _wfopen (imagePath.c_str (), L"rb");

    if (! pImageFile)
    {
      PLOG_ERROR << "Failed to open file!";
      return false;
    }

    else
    {
      std::vector <char>
              buffer         (maxLength);
      fread  (buffer.data (), maxLength, 1, pImageFile);
      rewind (                              pImageFile);

      for (auto& type : supported_formats)
      {
        if (SKIF_Util_HasFileSignature (buffer, type))
        {
          image_sig = &type;

          PLOG_INFO << "Detected an " << type.mime_type << " image";

          decoder =
             (type.mime_type == L"image/jpeg"                ) ?
                   (SKIV_Image_IsUltraHDR (imagePath.c_str ()) ? ImageDecoder_UHDR :
                                                                 SKIV_DEFAULT_GENERAL_PURPOSE_DECODER):
             (type.mime_type == L"image/png"                 ) ? ImageDecoder_stbi :
             //(type.mime_type == L"image/png"                 ) ? ImageDecoder_WIC  : // Use WIC for proper color correction and for decoding many PNG images that stbi cannot
             (type.mime_type == L"image/bmp"                 ) ? SKIV_DEFAULT_GENERAL_PURPOSE_DECODER :
             (type.mime_type == L"image/vnd.adobe.photoshop" ) ? ImageDecoder_PSD  : // SKIV's own reader (psd.inl), see ImageDecoder_PSD below
             (type.mime_type == L"image/gif"                 ) ? SKIV_DEFAULT_GENERAL_PURPOSE_DECODER :
             (type.mime_type == L"image/vnd.radiance"        ) ? ImageDecoder_HDR  :
           //(type.mime_type == L"image/x-targa"             ) ? ImageDecoder_stbi : // TGA has no real unique header identifier, so just use the file extension on those
             (type.mime_type == L"image/vnd.ms-photo"        ) ? ImageDecoder_WIC  :
             (type.mime_type == L"image/webp"                ) ? ImageDecoder_WebP : // libwebp (WIC needs the WebP Image Extensions)
             (type.mime_type == L"image/tiff"                ) ? ImageDecoder_WIC  :
             (type.mime_type == L"image/heif"                ) ? ImageDecoder_WIC  :
             (type.mime_type == L"image/heic"                ) ? ImageDecoder_WIC  :
             (type.mime_type == L"image/avif"                ) ? ImageDecoder_AVIF :
#if _WIN64
             (type.mime_type == L"image/jxl"                 ) ? ImageDecoder_JXL  :
#endif
             (type.mime_type == L"image/vnd-ms.dds"          ) ? ImageDecoder_DDS  :
#ifdef _M_X64
             (type.mime_type == L"image/x-exr"               ) ? ImageDecoder_EXR  :
#endif
                                                                 ImageDecoder_WIC;   // Not actually being used

          // None of this is technically correct other than the .hdr case,
          //   they can all be SDR or HDR.
          if (type.mime_type == L"image/vnd.radiance" || // .hdr
              type.mime_type == L"image/vnd.ms-photo" || // .jxr
              type.mime_type == L"image/avif"         || // .avif
              type.mime_type == L"image/x-exr")          // .exr
          {
            image.is_hdr = true;
          }

          break;
        }
      }
    }
  }

  SK_AutoFile _(pImageFile);

  // A preview: only of a JPEG (see the general purpose decoder), as only those (progressive ones) can be made quickly
  if (request.previewOnly && (decoder != ImageDecoder_WIC || image_sig == nullptr || image_sig->mime_type != L"image/jpeg"))
    return false;

  // The file, read into memory once, by whichever needs it first: the colors of PNGs, JPEGs and WebPs are read from it,
  //   then the decoders decode it (stb_image, and WIC if stb_image cannot)
  std::unique_ptr <unsigned char []> _scratchMemory;

  auto _ReadFile = [&](void) -> const uint8_t*
  {
    if (_scratchMemory == nullptr && pImageFile != nullptr)
    {
      _scratchMemory = std::make_unique <unsigned char []> (_.getInitialSize ());

      fseek  (pImageFile,                                 0, SEEK_SET  );
      fread  (_scratchMemory.get (), _.getInitialSize (), 1, pImageFile);
      rewind (pImageFile);
    }

    return _scratchMemory.get ( );
  };

  _ReadColorSource (image, image_sig, [&](void) { return _ReadFile ( ); }, _.getInitialSize ());

  // Animated images (APNG, GIF, WebP, AVIF, JPEG XL): all their frames, which the viewer plays. One that cannot be played
  //   (too large, or malformed) is loaded as a still image below: its first frame (an APNG: its default image).
  //     GIFs skip IsAnimatedImageFile, which only reads GIFs up to 64 MB: _LoadAnimatedImage counts their frames itself.
  //       AVIF: image sequences (by their ftyp box), whose frames libavif decodes (HDR ones are shown as still images).
  //         JPEG XL: by its basic info; HDR ones stay HDR.
  if (request.animatedImages && ! request.thumbnailOnly && image_sig != nullptr &&
     ((image_sig->mime_type == L"image/gif") ||
#ifdef _M_X64
      (image_sig->mime_type == L"image/jxl"  && _IsJXLAnimationFile (image.file_info.path)) ||
#endif
      (image_sig->mime_type == L"image/avif" && _IsAVIFSequenceFile (image.file_info.path)) ||
     ((image_sig->mime_type == L"image/png" ||
       image_sig->mime_type == L"image/webp") && IsAnimatedImageFile (image.file_info.path))))
  {
    if (_LoadAnimatedImage (image, wanted))
      return true;

    // Stopped, as the image is no longer wanted
    if (wanted && ! wanted ( ))
      return false;
  }

  PLOG_ERROR_IF(decoder == ImageDecoder_None) << "Failed to detect file type!";
  PLOG_DEBUG_IF(decoder == ImageDecoder_stbi) << "Using stbi decoder...";
  PLOG_DEBUG_IF(decoder == ImageDecoder_WIC ) << "Using WIC decoder...";
  PLOG_DEBUG_IF(decoder == ImageDecoder_DDS ) << "Using DDS decoder...";
#ifdef _M_X64
  PLOG_DEBUG_IF(decoder == ImageDecoder_JXL ) << "Using JPEG XL decoder...";
  PLOG_DEBUG_IF(decoder == ImageDecoder_EXR ) << "Using OpenEXR decoder...";
#endif
  PLOG_DEBUG_IF(decoder == ImageDecoder_HDR ) << "Using Radiance HDR decoder...";
  PLOG_DEBUG_IF(decoder == ImageDecoder_UHDR) << "Using Ultra HDR decoder...";
  PLOG_DEBUG_IF(decoder == ImageDecoder_WebP) << "Using libwebp decoder...";

  if (decoder == ImageDecoder_None)
    return false;

  if (decoder == ImageDecoder_UHDR)
  {
    _ReadFile ( );

    image.light_info.isHDR = true;
    image.is_hdr           = true;

    SKIV_Image_LoadUltraHDR (img, _scratchMemory.get (), static_cast <int> (_.getInitialSize ()));

    meta           = img.GetMetadata ();
    meta.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;

    converted = true;
    succeeded = true;
  }

  // Photoshop documents (PSD, PSB, PDD): their composite image, by SKIV's own reader (psd.inl), of every color mode and
  //   bit depth. WIC has no PSD codec, and stb_image reads only RGB ones (8 and 16 bpc) of PSDs (not PSBs). Their colors:
  //     those of their ICC profile (RGB ones are converted below, as other images' are), or sRGB, which 8 bpc ones are
  //       drawn as (an _SRGB format) and 16 bpc ones made linear from (half floats, as WIC's are). CMYK and Lab ones
  //         come converted to scRGB already, 32 bpc ones as linear light (HDR).
  if (decoder == ImageDecoder_PSD)
  {
    _ReadFile ( );

    std::string failure;

    if (! _DecodePSD (_scratchMemory.get ( ), _.getInitialSize ( ), image, img, failure))
    {
      PLOG_ERROR << "[Image Processing] Could not read the Photoshop document: " << failure;

      notices.push_back (ImGuiToast { ImGuiToastType::Error, 10000, "Could not read the Photoshop document", "%s", failure.c_str ( ) });
    }

    else
    {
      meta = img.GetMetadata ( );

      if (! _NeedsColorConversion (image.color_source))
      {
        if (meta.format == DXGI_FORMAT_R8G8B8A8_UNORM && img.OverrideFormat (DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
          meta.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

        else if (meta.format == DXGI_FORMAT_R16G16B16A16_UNORM)
        {
          DirectX::ScratchImage linear;

          if (SUCCEEDED (DirectX::Convert (*img.GetImage (0, 0, 0), DXGI_FORMAT_R16G16B16A16_FLOAT,
                                           DirectX::TEX_FILTER_SRGB_IN | DirectX::TEX_FILTER_FORCE_NON_WIC, 0.0f, linear)))
          {
            std::swap (img, linear);
            meta = img.GetMetadata ( );
          }
        }
      }

      succeeded = true;
    }
  }

  if (decoder == ImageDecoder_stbi)
  {
    // If desired_channels is non-zero, *channels_in_file has the number of components that _would_ have been
    // output otherwise. E.g. if you set desired_channels to 4, you will always get RGBA output, but you can
    // check *channels_in_file to see if it's trivially opaque because e.g. there were only 3 channels in the source image.

    int width            = 0,
        height           = 0,
        channels_in_file = 0,
        desired_channels = STBI_rgb_alpha;

    SKIV_STBI_CICP       = { };
    SKIV_STBI_SBIT       = { };
    SKIV_STBI_ResultInfo = { };
    SKIV_STBI_srgb       = false;

// Stop using STB, it was convenient to parse a few of the chunks,
//   but it cannot be used for anything else due to gamma issues.
//#define HAS_WORKING_STB_GAMMA
#define STBI_FLOAT
#if defined (STBI_FLOAT) || !defined(HAS_WORKING_STB_GAMMA)
    // Check whether the image is a HDR image or not
    image.light_info.isHDR = stbi_is_hdr_from_memory (_ReadFile ( ), static_cast <int> (_.getInitialSize ()));

    PLOG_VERBOSE << "STBI thinks the image is... " << ((image.light_info.isHDR) ? "HDR" : "SDR");

    // HDR10 PNGs (Rec. 2020 primaries, PQ): by their cICP chunk, or the cICP of their ICC profile (as SKIV and Special K
    //   write them), see _IsHDR10ColorSource. Decoded by WIC below, then converted to scRGB. Every other PNG is SDR.
    const bool hdr10 = (image_sig->mime_type == L"image/png") && _IsHDR10ColorSource (image.color_source);

    // HLG PNGs (BT.2100: Rec. 2020, Rec. 709 or Display P3 primaries), by their cICP or their ICC profile's cicp tag: as
    //   HDR10 ones, decoded by WIC, then converted (for a 1,000-nit display, see _HLGToDisplay)
    const uint8_t hlgPrimaries = (image_sig->mime_type == L"image/png" && ! hdr10) ? _HLGPrimaries (image.color_source) : 0;
    const bool    hlg          = (hlgPrimaries != 0);
    const bool    cicp         = hdr10 || hlg;

    SKIV_STBI_ICCP.iCCP = ! image.color_source.icc.empty ();

    // The significant bits of a PNG (sBIT), from its parsed chunks (see _ReadColorSourcePNG): the bytes as the chunk has
    //   them, red to alpha (a gray image's in red)
    if (image_sig->mime_type == L"image/png")
      memcpy (&SKIV_STBI_SBIT, image.color_source.sbit, std::min <size_t> (image.color_source.sbit_count, sizeof (SKIV_STBI_SBIT)));

    float*                pixels = cicp ?
                                 nullptr :
                                   stbi_loadf_from_memory (_scratchMemory.get (), static_cast <int> (_.getInitialSize ()), &width, &height, &channels_in_file, desired_channels);

    // stb_image reads a cICP chunk into SKIV_STBI_CICP itself: only HDR10 and HLG are taken from it (others crashed the
    //   HDR path)
    if (hdr10 || hlg)
    {
      SKIV_STBI_CICP.primaries     = (hlg) ? hlgPrimaries :  9;
      SKIV_STBI_CICP.transfer_func = (hlg) ?           18 : 16;
      SKIV_STBI_CICP.matrix_coeffs =  0;
    }

    else
      SKIV_STBI_CICP = { };
    typedef float         pixel_size;
    DXGI_FORMAT           dxgi_format = DXGI_FORMAT::DXGI_FORMAT_R32G32B32A32_FLOAT;
#ifndef STBI_FLOAT
    unsigned char*        pixels = stbi_load  (szPath.c_str(), &width, &height, &channels_in_file, desired_channels);
    typedef unsigned char pixel_size;
    constexpr DXGI_FORMAT dxgi_format = DXGI_FORMAT::DXGI_FORMAT_R8G8B8A8_UNORM;
#endif

    // Fall back to using WIC if STB fails to parse the file
    if (pixels == NULL && SKIV_STBI_CICP.primaries == 0)
    {
      decoder = ImageDecoder_WIC;
      PLOG_INFO << "[Image Processing] Decoding with WIC as stb_image failed with: " << stbi_failure_reason ( );
    }

    else if (pixels != nullptr && SKIV_STBI_srgb && !cicp && !SKIV_STBI_ICCP.iCCP)
    {
      decoder = ImageDecoder_WIC;
      PLOG_INFO << "[Image Processing] Decoding with WIC as stb_image does not decode sRGB properly.";

      stbi_image_free (pixels);
      pixels = nullptr;
    }
#endif

    else
    {
#ifdef _DEBUG

      PLOG_VERBOSE << "SKIV_STBI_cICP:";
      PLOG_VERBOSE << ".primaries    : " << (int)SKIV_STBI_CICP.primaries;
      PLOG_VERBOSE << ".transfer_func: " << (int)SKIV_STBI_CICP.transfer_func;
      PLOG_VERBOSE << ".matrix_coeffs: " << (int)SKIV_STBI_CICP.matrix_coeffs;
      PLOG_VERBOSE << ".full_range   : " << (int)SKIV_STBI_CICP.full_range;

#endif // _DEBUG

      if (SKIV_STBI_CICP.primaries != 0)
      {
        if (SKIV_STBI_SBIT.red_bits > 8)
          dxgi_format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        else
          dxgi_format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

        assert (SKIV_STBI_CICP.transfer_func == 16 || SKIV_STBI_CICP.transfer_func == 18); // ST 2084, or HLG
        assert (SKIV_STBI_CICP.matrix_coeffs ==  0); // Identity
        // RGB is currently the only supported color model in PNG,
        //   and as such Matrix Coefficients shall be set to 0.
        //
        // But presumably it may eventually also be:
        //    0 (RGB)
        //    9 (BT.2020 Non-Constant Luminance)
        //   10 (BT.2020 Constant Luminance)
        //   14 (BT.2100 ICtCp)

        image.light_info.isHDR = true;
        image.is_hdr           = true;
      }

      meta.width     = width;
      meta.height    = height;
      meta.depth     = 1;
      meta.arraySize = 1;
      meta.mipLevels = 1;
      meta.format    = dxgi_format; // STBI_rgb_alpha
      meta.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;

      if ( dxgi_format == DXGI_FORMAT_R32G32B32A32_FLOAT  ||
         ((dxgi_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           dxgi_format == DXGI_FORMAT_R16G16B16A16_FLOAT) && image.is_hdr))
      {
#ifndef HAS_WORKING_STB_GAMMA
        if (! ((dxgi_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                dxgi_format == DXGI_FORMAT_R16G16B16A16_FLOAT) && image.is_hdr))
        {
          decoder = ImageDecoder_WIC;
          PLOG_INFO << "[Image Processing] Decoding it with WIC: it is SDR, which stb_image does not decode correctly (no sRGB curve)";
        }
#endif
        // Good grief this is inefficient, let's convert it to something reasonable...
        DirectX::ScratchImage raw_fp32_img;

        // Check for BT.2020 using ST.2084 (HDR10), or HLG
        if ( (SKIV_STBI_CICP.primaries     ==  9 &&
              SKIV_STBI_CICP.transfer_func == 16) || hlg )
        {
          DirectX::ScratchImage temp_img  = { };
          DirectX::ScratchImage temp_img2 = { };

          if (SUCCEEDED (
              DirectX::LoadFromWICMemory (
                _scratchMemory.get (), _.getInitialSize (),
                  DirectX::WIC_FLAGS_FILTER_POINT | DirectX::WIC_FLAGS_FORCE_LINEAR,
                    &meta, temp_img)))
          {
            image.bpc      =
              (int)DirectX::BitsPerColor (meta.format);
            image.channels =
              DirectX::HasAlpha     (meta.format) ? 4 : 3; // Expect 3... 4 would be weird for an HDR image

            PLOG_INFO << ((hlg) ? "HLG PNG detected (decoded as for a 1,000-nit display), transforming to scRGB..."
                                : "HDR10 PNG detected, transforming to scRGB...");

            const float* weights = _LuminanceWeights (hlgPrimaries);

            // PNG will be loaded as UNORM, we need to convert to float...
            if (SUCCEEDED (DirectX::Convert        (*temp_img.GetImages (), DXGI_FORMAT_R16G16B16A16_FLOAT, DirectX::TEX_FILTER_DEFAULT, 0.0f, temp_img2)))
            if (SUCCEEDED (img.InitializeFromImage (*temp_img2.GetImage (0,0,0))))
            {
              using namespace DirectX;

              TransformImage ( temp_img2.GetImages     (),
                               temp_img2.GetImageCount (),
                               temp_img2.GetMetadata   (),
              [&](XMVECTOR* outPixels, const XMVECTOR* inPixels, size_t width, size_t y)
              {
                UNREFERENCED_PARAMETER(y);

                for (size_t j = 0; j < width; ++j)
                {
                  XMVECTOR v = inPixels [j];
                  XMVECTOR r;

                  if (! hlg)
                    r = XMVector3Transform (SKIV_Image_PQToLinear (v), c_Bt2100toscRGB);

                  else
                  {
                    // Display light (1.0: 10,000 nits), then scRGB (1.0: 80 nits) of its primaries
                    const float signal [3] = { XMVectorGetX (v), XMVectorGetY (v), XMVectorGetZ (v) };
                    float       light  [3];
                    _HLGToDisplay (signal, weights, light);

                    const XMVECTOR l = XMVectorSet (light [0], light [1], light [2], 0.0f);

                    r = (hlgPrimaries == 1)  ? XMVectorScale (l, 125.0f) :
                        (hlgPrimaries == 12) ? XMVectorScale (XMVector3Transform (l, c_fromDCIP3to709), 125.0f)
                                             : XMVector3Transform (l, c_Bt2100toscRGB);
                  }

                  outPixels[j] = XMVectorSetW(r, XMVectorGetW(v));
                }
              }, img );

              meta.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
              converted   = true;
              succeeded   = true;

              if (SKIV_STBI_SBIT.red_bits != 0)
              {
                image.bpc = SKIV_STBI_SBIT.red_bits;

                image.channels = 0;

                if (SKIV_STBI_SBIT.red_bits   > 0) image.channels++;
                if (SKIV_STBI_SBIT.green_bits > 0) image.channels++;
                if (SKIV_STBI_SBIT.blue_bits  > 0) image.channels++;
                if (SKIV_STBI_SBIT.alpha_bits > 0) image.channels++;
              }
            }
          }
        }

        if ((! converted) && SUCCEEDED (raw_fp32_img.Initialize2D (meta.format, width, height, 1, 1)))
        {
          size_t   imageSize = width * height * desired_channels * sizeof (pixel_size);
          uint8_t* pDest     = raw_fp32_img.GetImage (0, 0, 0)->pixels;
          memcpy  (pDest, pixels, imageSize);

          image.bpc      = SKIV_STBI_ResultInfo.bits_per_channel;
          image.channels = channels_in_file;

          if (image.bpc > 32)
              image.bpc = 32;

          // Still overkill for SDR, but we're saving some VRAM...
          const DXGI_FORMAT final_format =
            image.bpc <=  8 ? //image.channels == 1 ? DXGI_FORMAT_R16_UNORM          :
                              //image.channels == 2 ? DXGI_FORMAT_R16G16_UNORM       :
                              //image.channels == 3 ? DXGI_FORMAT_R16G16B16A16_UNORM :
                              //image.channels == 4 ? DXGI_FORMAT_R16G16B16A16_UNORM
                              //                      : DXGI_FORMAT_UNKNOWN
                              image.channels == 1 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB            :
                              image.channels == 2 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB          :
                              image.channels == 3 ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB :
                              image.channels == 4 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                                                  : DXGI_FORMAT_UNKNOWN
                            :
            image.bpc <= 10 ? //image.channels == 1 ? DXGI_FORMAT_R16_UNORM          :
                              //image.channels == 2 ? DXGI_FORMAT_R16G16_UNORM       :
                              //image.channels == 3 ? DXGI_FORMAT_R16G16B16A16_UNORM :
                              //image.channels == 4 ? DXGI_FORMAT_R16G16B16A16_UNORM
                              //                      : DXGI_FORMAT_UNKNOWN
                              image.channels == 1 ? DXGI_FORMAT_R10G10B10A2_UNORM :
                              image.channels == 2 ? DXGI_FORMAT_R10G10B10A2_UNORM :
                              image.channels == 3 ? DXGI_FORMAT_R10G10B10A2_UNORM :
                              image.channels == 4 ? DXGI_FORMAT_R10G10B10A2_UNORM
                                                  : DXGI_FORMAT_UNKNOWN
                            :
            image.bpc == 16 ? image.channels == 1 ? DXGI_FORMAT_R16G16B16A16_UNORM          :
                              image.channels == 2 ? DXGI_FORMAT_R16G16B16A16_UNORM       :
                              image.channels == 3 ? DXGI_FORMAT_R16G16B16A16_UNORM :
                              image.channels == 4 ? DXGI_FORMAT_R16G16B16A16_UNORM
                                                    : DXGI_FORMAT_UNKNOWN
                            :
            image.bpc >= 32 ? image.channels == 1 ? DXGI_FORMAT_R32G32B32A32_FLOAT       :
                              image.channels == 2 ? DXGI_FORMAT_R32G32B32A32_FLOAT    :
                              image.channels == 3 ? DXGI_FORMAT_R32G32B32A32_FLOAT :
                              image.channels == 4 ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                                    : DXGI_FORMAT_UNKNOWN
                                                    : DXGI_FORMAT_UNKNOWN;

          if (SUCCEEDED (DirectX::Convert (*raw_fp32_img.GetImages (), final_format, DirectX::TEX_FILTER_DEFAULT, 0.0f, img)))
          {
            meta.format = final_format;
            converted   = true;
            succeeded   = true;
          }
        }
      }

      if (converted == false && SUCCEEDED (img.Initialize2D (meta.format, width, height, 1, 1)))
      {
        image.bpc      = SKIV_STBI_ResultInfo.bits_per_channel;
        image.channels = channels_in_file;

        size_t   imageSize = width * height * desired_channels * sizeof (pixel_size);
        uint8_t* pDest     = img.GetImage(0, 0, 0)->pixels;
        memcpy  (pDest, pixels, imageSize);

        succeeded = true;
      }

      stbi_image_free (pixels);
      pixels = nullptr;
    }
  }

  // WebP still images (and an animated one's first frame): libwebp, or WIC if it cannot decode it
  if (decoder == ImageDecoder_WebP)
  {
    _ReadFile ( );

    uint32_t              width    = 0,
                          height   = 0;
    std::vector <uint8_t> rgba;
    WebPBitstreamFeatures features = { };

    if (_DecodeWebPStill (_scratchMemory.get (), _.getInitialSize (), width, height, rgba) &&
        WebPGetFeatures  (_scratchMemory.get (), _.getInitialSize (), &features) == VP8_STATUS_OK &&
        SUCCEEDED (img.Initialize2D (DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, width, height, 1, 1)))
    {
      memcpy (img.GetPixels (), rgba.data (), std::min (rgba.size (), img.GetPixelsSize ()));

      meta           = img.GetMetadata ();
      image.bpc      = 8;
      image.channels = (features.has_alpha) ? 4 : 3;

      succeeded      = true;
    }

    else
    {
      decoder = ImageDecoder_WIC;
      PLOG_ERROR << "Using WIC decoder due to libwebp failing to decode the image";
    }
  }

  if (decoder == ImageDecoder_WIC)
  {
    _ReadFile ( );

    const bool jpeg        = (image_sig != nullptr && image_sig->mime_type == L"image/jpeg");
    const bool progressive = (jpeg && _IsProgressiveJPEG (_scratchMemory.get (), _.getInitialSize ()));

    // A thumbnail (or preview) only, of a JPEG: decoded at about its size (much quicker), otherwise at its full size.
    //   A progressive one: its first scans, at an eighth of its size (WIC decodes all of its scans even when it scales it);
    //     a preview of anything else is not made (it would take as long as the image).
    bool scaled = false;

    if (request.thumbnailOnly && request.thumbnailSize > 0 && jpeg)
    {
      scaled =
        (progressive && SUCCEEDED (_LoadJPEGPreview (_scratchMemory.get (), _.getInitialSize (), (request.previewOnly) ? 0 : request.thumbnailSize, image.color_source,
                                                     meta, img, image.source_size)));

      if (request.previewOnly && ! scaled)
        return false;

      if (! scaled)
        scaled =
          SUCCEEDED (_LoadScaledFromWICMemory (_scratchMemory.get (), _.getInitialSize (), request.thumbnailSize, meta, img, image.source_size));
    }

    // A progressive JPEG in full: by stb_image, which decodes them several times quicker than WIC (whose decoder works
    //   on one thread, and converts CMYK slowly), unless it cannot (WIC then decodes it)
    const bool stbi = (! scaled && progressive && ! request.thumbnailOnly &&
                       SUCCEEDED (_LoadProgressiveJPEG (_scratchMemory.get (), _.getInitialSize (), image.color_source, meta, img)));

    if (scaled || stbi || SUCCEEDED (
        DirectX::LoadFromWICMemory (
          _scratchMemory.get (), _.getInitialSize (),
            DirectX::WIC_FLAGS_FILTER_POINT | DirectX::WIC_FLAGS_IGNORE_SRGB, // sRGB or not: decided below
              &meta, img,
          [&](IWICMetadataQueryReader* metadataReader) noexcept
          {
            if (!metadataReader) return;

            PROPVARIANT value;
            PropVariantInit(&value);

            if (SUCCEEDED(metadataReader->GetMetadataByName(L"/sRGB/RenderingIntent", &value)))
            {
              // Presence of this data indicates that the image cannot be HDR
              image.not_hdr = true;
              PropVariantClear(&value);
            }

          })))
    {
      image.bpc      =
        (int)DirectX::BitsPerColor (meta.format);
      image.channels =
        (DirectX::HasAlpha (meta.format) && ! jpeg) ? 4 : 3; // 2 and 1 channel images are unsupported for now
                                                             //   (JPEGs: none have alpha, though stb_image's are RGBA)

      // HDR10 (TIFF, JPEG XR...): only when the file says so, not every 16-bit image without a PNG sRGB chunk
      if (image.bpc >= 16 &&
          meta.format == DXGI_FORMAT_R16G16B16A16_UNORM &&
          _IsHDR10ColorSource (image.color_source))
      {
        image.is_hdr = true;
        image.light_info.isHDR = true;

        DirectX::ScratchImage temp_img2 = { };

        PLOG_INFO << "HDR image detected";
        // PNG will be loaded as UNORM, we need to convert to float...
        if (SUCCEEDED(DirectX::Convert(*img.GetImages(), DXGI_FORMAT_R16G16B16A16_FLOAT, DirectX::TEX_FILTER_DEFAULT, 0.0f, temp_img2)))
          if (SUCCEEDED(img.InitializeFromImage(*temp_img2.GetImage(0, 0, 0))))
          {
            using namespace DirectX;
            TransformImage(temp_img2.GetImages(),
              temp_img2.GetImageCount(),
              temp_img2.GetMetadata(),
              [&](XMVECTOR* outPixels, const XMVECTOR* inPixels, size_t width, size_t y)
              {
                UNREFERENCED_PARAMETER(y);

                for (size_t j = 0; j < width; ++j)
                {
                  XMVECTOR v = inPixels[j];

                  XMVECTOR r =
                    XMVector3Transform(SKIV_Image_PQToLinear(v), c_Bt2100toscRGB);

                  outPixels[j] = XMVectorSetW(r, XMVectorGetW(v));
                }

              }, img);

            meta.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            converted = true;
            succeeded = true;
          }
      }

      // HDR of fewer bits (8-bpc JPEGs: as SKIV writes them, and as Chromium shows them), by their ICC profile: PQ or HLG
      //   by its cicp tag, or HDR10 by its name (see _IsHDR10ColorSource). Taken as SDR before, of the profile's colors
      //     (whose tone mapping made them dim).
      else if (! image.is_hdr && image.bpc < 16 && DirectX::FormatDataType (meta.format) == DirectX::FORMAT_TYPE_UNORM)
      {
        uint8_t hdrPrimaries = 0;
        bool    hdrHLG       = false;

        bool hdr =
          _HDRTransfer (image.color_source, hdrPrimaries, hdrHLG);

        if (! hdr && _IsHDR10ColorSource (image.color_source))
        {
          hdr          = true;
          hdrPrimaries = 9; // Rec. 2020
          hdrHLG       = false;
        }

        DirectX::ScratchImage scrgb;

        if (hdr && _HDRToScRGB (*img.GetImage (0, 0, 0), hdrPrimaries, hdrHLG, scrgb))
        {
          std::swap (img, scrgb);

          meta.format            = DXGI_FORMAT_R16G16B16A16_FLOAT;
          image.is_hdr           = true;
          image.light_info.isHDR = true;
          converted              = true;

          PLOG_INFO << "[Image Processing] HDR image of " << image.bpc << " bpc detected (" << _DescribeColorSource (image.color_source) << ")";
        }
      }

      if (image.is_hdr && (image_sig->mime_type == L"image/vnd.ms-photo" ||
                           image_sig->mime_type == L"image/avif"))
      {
        if (DirectX::BitsPerColor (meta.format) < 16)
        {
          PLOG_INFO << "HDR capable image format does not contain HDR pixels... demoting to SDR!";

          image.is_hdr = false; // Made sRGB below
        }

        else
        {
          image.light_info.isHDR = true;
        }
      }

      // SDR images (integer formats): their colors are sRGB, unless the file says they are linear. The shaders take the
      //   texture's values as linear, so they become an _SRGB format (8 bpc), or are made linear here (more bits).
      //     DirectXTex is not asked (WIC_FLAGS_IGNORE_SRGB): it takes any image without Exif ColorSpace 1 or a PNG sRGB
      //       chunk for a linear one, so pictures with ColorSpace 65535 (uncalibrated) showed washed out.
      //         Images of other colors (wide gamut: see color_convert.inl) are left as they are decoded (as RGBA), and
      //           converted to scRGB after all the decoders.
      const bool sdr_wide =
        (! image.is_hdr && DirectX::FormatDataType (meta.format) == DirectX::FORMAT_TYPE_UNORM &&
           _NeedsColorConversion (image.color_source));

      const bool sdr_srgb =
        (! image.is_hdr && ! sdr_wide && ! DirectX::IsSRGB (meta.format) &&
           DirectX::FormatDataType (meta.format) == DirectX::FORMAT_TYPE_UNORM &&
         ! _IsLinearColorSource (image.color_source));

      // Grayscale, and formats of fewer bits (or without an _SRGB form): as RGBA of 8 or 16 bpc
      if ((sdr_srgb || sdr_wide) && DirectX::MakeSRGB (meta.format) == meta.format && meta.format != DXGI_FORMAT_R16G16B16A16_UNORM)
      {
        const DXGI_FORMAT rgba = (DirectX::BitsPerColor (meta.format) <= 8) ? DXGI_FORMAT_R8G8B8A8_UNORM
                                                                            : DXGI_FORMAT_R16G16B16A16_UNORM;
        DirectX::ScratchImage expanded;

        if (SUCCEEDED (DirectX::Convert (*img.GetImages (), rgba, DirectX::TEX_FILTER_DEFAULT, 0.0f, expanded)))
        {
          std::swap (img, expanded);
          meta.format = rgba;
        }
      }

      if (sdr_srgb && DirectX::MakeSRGB (meta.format) != meta.format)
      {
        if (img.OverrideFormat (DirectX::MakeSRGB (meta.format)))
          meta.format = DirectX::MakeSRGB (meta.format);
      }

      else if (sdr_srgb)
      {
        using namespace DirectX;

        TransformImage ( *img.GetImages (),
           [&]( _Out_writes_ (width)       XMVECTOR* outPixels,
                 _In_reads_  (width) const XMVECTOR* inPixels,
                                           size_t    width,
                                           size_t )
          {
            for (size_t j = 0; j < width; ++j)
            {
              XMVECTOR value =
               inPixels [j];
              outPixels [j] =
                XMColorSRGBToRGB (
                  XMVectorSaturate (value)
                );
            }
          }, img_srgb
        );

        std::swap (img, img_srgb);
      }

      succeeded = true;
    }
  }

  if (decoder == ImageDecoder_DDS)
  {
    _ReadFile ( );

    if (SUCCEEDED (
        DirectX::LoadFromDDSMemory (
          _scratchMemory.get (), _.getInitialSize (),
            DirectX::DDS_FLAGS_PERMISSIVE,
              &meta, img)))
    {
      succeeded = true;
      meta = img.GetMetadata ( );

      image.bpc      = static_cast <int> (DirectX::BitsPerColor      (meta.format));
      image.channels =                    SKIV_DXGI_NumberOfChannels (meta.format);
      image.is_dds   = true;

      // What it says about its texture, for the details panel (as loaded, before any conversion for display)
      dds_info_s& dds = image.dds;

      dds.valid      = true;
      dds.format     = meta.format;
      dds.width      = static_cast <uint32_t> (meta.width);
      dds.height     = static_cast <uint32_t> (meta.height);
      dds.depth      = static_cast <uint32_t> (meta.depth);
      dds.mip_levels = static_cast <uint32_t> (meta.mipLevels);
      dds.array_size = static_cast <uint32_t> (meta.IsCubemap ( ) ? meta.arraySize / 6 : meta.arraySize);
      dds.dimension  = static_cast <uint32_t> (meta.dimension) - 1; // TEX_DIMENSION_TEXTURE1D is 2
      dds.cubemap    = meta.IsCubemap    ( );
      dds.alpha_mode = meta.GetAlphaMode ( );
      dds.data_size  = img.GetPixelsSize ( );

      // Its own header: "DDS ", DDS_HEADER (124 bytes), and DDS_HEADER_DXT10 (20 bytes) if the pixel format's FourCC is "DX10"
      const uint8_t* file = reinterpret_cast <const uint8_t*> (_scratchMemory.get ( ));
      const size_t   size = _.getInitialSize ( );

      auto _U32 = [&](size_t offset) -> uint32_t
      {
        uint32_t value = 0;
        if (offset + sizeof (value) <= size)
          memcpy (&value, file + offset, sizeof (value));
        return value;
      };

      constexpr uint32_t DDPF_FOURCC = 0x4;

      if (size >= 4 + 124)
      {
        dds.header_flags  = _U32 (  8);
        dds.pitch_or_size = _U32 ( 20);
        dds.pf_flags      = _U32 ( 80);
        dds.pf_bit_count  = _U32 ( 88);
        dds.pf_masks [0]  = _U32 ( 92);
        dds.pf_masks [1]  = _U32 ( 96);
        dds.pf_masks [2]  = _U32 (100);
        dds.pf_masks [3]  = _U32 (104);
        dds.caps          = _U32 (108);
        dds.caps2         = _U32 (112);

        if (dds.pf_flags & DDPF_FOURCC)
        {
          const uint32_t fourcc = _U32 (84);

          // Mostly characters ("DXT1"), but some are D3DFORMAT numbers (36: D3DFMT_A16B16G16R16, 113: D3DFMT_A16B16G16R16F...)
          bool printable = true;
          for (int i = 0; i < 4; ++i)
          {
            const char c = static_cast <char> ((fourcc >> (8 * i)) & 0xFF);
            printable &= (c >= 0x20 && c < 0x7F);
            dds.fourcc [i] = c;
          }

          if (! printable)
            snprintf (dds.fourcc, sizeof (dds.fourcc), "%u", fourcc % 10000);

          if (fourcc == 0x30315844 /* "DX10" */ && size >= 4 + 124 + 20)
          {
            dds.dx10_header = true;
            dds.dx10_format = _U32 (128);
            dds.dx10_misc   = _U32 (136);
            dds.dx10_misc2  = _U32 (144);
          }
        }
      }

      if (DirectX::MakeTypeless (meta.format) == DXGI_FORMAT_BC6H_TYPELESS)
      {
        image.is_hdr = true;
      }
    }
  }

#ifdef OpenEXR
#ifdef _M_X64
  if (decoder == ImageDecoder_EXR)
  {
    using namespace DirectX;

    TexMetadata exr_meta;

    if (SUCCEEDED (LoadFromEXRFile (imagePath.c_str (), &exr_meta, img)))
    {
      image.bpc      = static_cast <int> (DirectX::BitsPerColor (exr_meta.format));
      image.channels =               3 + (DirectX::HasAlpha     (exr_meta.format) ?
                                                                                1 : 0);

      succeeded = true;

      image.light_info.isHDR = true;
      image.is_hdr           = true;

      image.width    = static_cast <float> (exr_meta.width);
      image.height   = static_cast <float> (exr_meta.height);

      meta.format    = DXGI_FORMAT_R16G16B16A16_FLOAT;
      meta.width     = static_cast <size_t> (image.width);
      meta.height    = static_cast <size_t> (image.height);
      meta.depth     = 1;
      meta.arraySize = 1;
      meta.mipLevels = 1;
      meta.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;
    }
  }
#endif
#endif

  if (decoder == ImageDecoder_HDR)
  {
    _ReadFile ( );

    using namespace DirectX;

    TexMetadata hdr_meta;

    if (SUCCEEDED (LoadFromHDRMemory (_scratchMemory.get (), _.getInitialSize (), &hdr_meta, img)))
    {
      image.bpc      = static_cast <int> (DirectX::BitsPerColor (hdr_meta.format));
      image.channels =               3 + (DirectX::HasAlpha     (hdr_meta.format) ?
                                                                                1 : 0);

      succeeded = true;

      image.light_info.isHDR = true;
      image.is_hdr           = true;

      image.width    = static_cast <float> (hdr_meta.width);
      image.height   = static_cast <float> (hdr_meta.height);

      meta.format    = hdr_meta.format;
      meta.width     = static_cast <size_t> (image.width);
      meta.height    = static_cast <size_t> (image.height);
      meta.depth     = 1;
      meta.arraySize = 1;
      meta.mipLevels = 1;
      meta.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;
    }
  }

  if (decoder == ImageDecoder_AVIF)
  {
    if (! isAVIFEncoderAvailable ())
    {
      PLOG_ERROR << L"Unworkable libavif DLL present, will attempt to re-download the next time an AVIF image is decoded.";
    }

    else
    {
      auto avif_decoder =
        SK_avifDecoderCreate ();

      SYSTEM_INFO     si = { };
      GetSystemInfo (&si);

#if _WIN64
      avif_decoder->maxThreads =
        std::min (64U, std::min ((UINT)si.dwNumberOfProcessors, (UINT)__popcnt64 (si.dwActiveProcessorMask)));
#else
      avif_decoder->maxThreads =
        std::min (32U, std::min ((UINT)si.dwNumberOfProcessors, (UINT)__popcnt   (si.dwActiveProcessorMask)));
#endif

      _ReadFile ( );

      SK_avifDecoderSetIOMemory (avif_decoder, _scratchMemory.get (), _.getInitialSize ());

      if (SK_avifDecoderParse (avif_decoder) != AVIF_RESULT_OK)
        PLOG_ERROR << "libavif could not read the image: " << avif_decoder->diag.error;

      // We only want 1 image, if there are more... too bad.
      if (SK_avifDecoderNextImage  (avif_decoder) == AVIF_RESULT_OK)
      {
        avifRGBImage                 rgb;
        SK_avifRGBImageSetDefaults (&rgb, avif_decoder->image);

        // Its color information: the ICC profile and nclx (cICP), both of which it may have
        image.color_source.origin     = "AVIF";
        image.color_source.has_cicp   = (avif_decoder->image->colorPrimaries          != AVIF_COLOR_PRIMARIES_UNSPECIFIED ||
                                         avif_decoder->image->transferCharacteristics != AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED);
        image.color_source.primaries  = static_cast <uint8_t> (avif_decoder->image->colorPrimaries);
        image.color_source.transfer   = static_cast <uint8_t> (avif_decoder->image->transferCharacteristics);
        image.color_source.matrix     = static_cast <uint8_t> (avif_decoder->image->matrixCoefficients);
        image.color_source.full_range = (avif_decoder->image->yuvRange == AVIF_RANGE_FULL) ? 1 : 0;

        _SetICC (image.color_source, avif_decoder->image->icc.data, avif_decoder->image->icc.size);

        int bpc = rgb.depth;
        // Of more than 8 bpc, but of an SDR curve (Rec. 709, sRGB, a gamma, linear...): SDR, converted to scRGB below from
        //   its colors (cICP or ICC profile). The HDR conversions take every image of more than 8 bpc for PQ.
        const uint32_t transfer = avif_decoder->image->transferCharacteristics;
        const bool     sdr_high_bit =
          (avif_decoder->image->depth > 8) &&
          (transfer ==  1 || transfer ==  4 || transfer ==  5 || transfer ==  6 || transfer ==  7 ||
           transfer ==  8 || transfer == 13 || transfer == 14 || transfer == 15 || transfer == 17);

        bool is_hdr_image = (avif_decoder->image->depth > 8 && ! sdr_high_bit) ||
          (avif_decoder->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084);

        if (avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_UNSPECIFIED)
        {
          //ideally try to retrieve primaries from icc here
        }

        bool bHasAlpha = avif_decoder->image->alphaPlane ? true : false;

        DXGI_FORMAT dxgi_format = is_hdr_image  ? DXGI_FORMAT_R16G16B16A16_FLOAT  :
                                  sdr_high_bit  ? DXGI_FORMAT_R16G16B16A16_UNORM  :
                                     bHasAlpha  ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB :
                                                  DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ;

        rgb.depth       = (is_hdr_image || sdr_high_bit) ? 16 : 8;
        rgb.format      = (is_hdr_image || sdr_high_bit) ? AVIF_RGB_FORMAT_RGBA : AVIF_RGB_FORMAT_BGRA;
#if _WIN64
        rgb.maxThreads  = std::min (64U, std::min ((UINT)si.dwNumberOfProcessors, (UINT)__popcnt64 (si.dwActiveProcessorMask)));
#else
        rgb.maxThreads  = std::min (32U, std::min ((UINT)si.dwNumberOfProcessors, (UINT)__popcnt   (si.dwActiveProcessorMask)));
#endif
        rgb.ignoreAlpha = false;
        rgb.isFloat     = is_hdr_image ? true : false;

        SK_avifRGBImageAllocatePixels (                     &rgb);
        SK_avifImageYUVToRGB          (avif_decoder->image, &rgb);

        image.width    = static_cast <float> (rgb.width);
        image.height   = static_cast <float> (rgb.height);

        DirectX::ScratchImage temp_img;

        if (SUCCEEDED (temp_img.Initialize2D (dxgi_format, static_cast <size_t> (image.width),
                                                           static_cast <size_t> (image.height), 1, 1)))
        {
          using namespace DirectX;

          image.channels = bHasAlpha ? 4 : 3;
          image.bpc      = bpc;

          // XXX
          image.light_info.isHDR = is_hdr_image;
          image.is_hdr           = is_hdr_image;

          succeeded      = true;

          meta.format    = dxgi_format;
          meta.width     = static_cast <size_t> (image.width);
          meta.height    = static_cast <size_t> (image.height);
          meta.depth     = 1;
          meta.arraySize = 1;
          meta.mipLevels = 1;
          meta.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;

          void*  pixels_buffer      = static_cast <void *>(temp_img.GetPixels ());

#ifdef _DEBUG
          size_t pixels_buffer_size = temp_img.GetPixelsSize ();
          assert (pixels_buffer_size >= rgb.rowBytes * rgb.height);
#endif

          memcpy (pixels_buffer, rgb.pixels, rgb.rowBytes * rgb.height);

          if (avif_decoder->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED)
          {
            notices.push_back (ImGuiToast
              {
                ImGuiToastType::Error,
                10000,
                "Unspecified AVIF Transfer Characteristics: %d",
                avif_decoder->image->transferCharacteristics
              }
            );
          }

          // SDR of more than 8 bpc: its encoded values (16-bit) converted to scRGB, from its colors (sRGB included); a
          //   linear Rec. 709 one is drawn as it is
          if (sdr_high_bit)
          {
            cmsHPROFILE           source = _CreateSDRSourceProfile (image.color_source);
            const DirectX::Image* in     = temp_img.GetImage (0, 0, 0);
            bool                  done   = (source == nullptr);

            if (source != nullptr)
            {
              if (SUCCEEDED (img.Initialize2D (DXGI_FORMAT_R16G16B16A16_FLOAT, in->width, in->height, 1, 1)) &&
                  _ConvertToScRGB (source, TYPE_RGBA_16, in->pixels, in->rowPitch, img.GetPixels (), img.GetImage (0, 0, 0)->rowPitch,
                                   static_cast <uint32_t> (in->width), static_cast <uint32_t> (in->height)))
              {
                meta.format  = DXGI_FORMAT_R16G16B16A16_FLOAT;
                image.is_wcg = _NeedsColorConversion (image.color_source);
                done         = true;

                PLOG_INFO << "[Image Processing] Converted the " << avif_decoder->image->depth << "-bpc AVIF image's colors ("
                          << _DescribeColorSource (image.color_source) << ") to scRGB";
              }

              cmsCloseProfile (source);
            }

            PLOG_WARNING_IF (! done) << "Could not convert the " << avif_decoder->image->depth << "-bpc AVIF image's colors";

            if (meta.format != DXGI_FORMAT_R16G16B16A16_FLOAT)
              std::swap (img, temp_img);

            temp_img.Release ();
          }

          // HDR: the signal to display light (1.0: 10,000 nits), by its transfer: HLG (BT.2100, for a 1,000-nit display,
          //   see _HLGToDisplay, on the luminance of its own primaries), or else PQ. The primaries are converted below.
          const bool hlg =
            (avif_decoder->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_HLG);

          const float* lumaWeights = [&](void) -> const float*
          {
            static constexpr float bt2020 [3] = { 0.2627f, 0.6780f, 0.0593f },
                                   bt709  [3] = { 0.2126f, 0.7152f, 0.0722f },
                                   p3     [3] = { 0.2290f, 0.6917f, 0.0793f },
                                   bt601  [3] = { 0.2124f, 0.7011f, 0.0866f },
                                   xyz    [3] = { 0.0f,    1.0f,    0.0f    };

            switch (avif_decoder->image->colorPrimaries)
            {
              case AVIF_COLOR_PRIMARIES_XYZ:    return xyz;
              case AVIF_COLOR_PRIMARIES_BT601:  return bt601;
              case AVIF_COLOR_PRIMARIES_DCI_P3: return p3;
              case AVIF_COLOR_PRIMARIES_BT709:  return bt709;
              default:                          return bt2020;
            }
          } ( );

          auto _ToLinear = [&](XMVECTOR v) -> XMVECTOR
          {
            if (! hlg)
              return SKIV_Image_PQToLinear (v);

            const float signal [3] = { XMVectorGetX (v), XMVectorGetY (v), XMVectorGetZ (v) };
            float       light  [3];

            _HLGToDisplay (signal, lumaWeights, light);
            return XMVectorSet (light [0], light [1], light [2], XMVectorGetW (v));
          };

          PLOG_INFO_IF (hlg) << "[Image Processing] HLG AVIF image: decoded as for a 1,000-nit display";

          if (avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_XYZ)
          {
            if ( SUCCEEDED ( TransformImage (*temp_img.GetImages (),
                  [&](      XMVECTOR* outPixels,
                      const XMVECTOR* inPixels,
                            size_t    width,
                            size_t    y)
                  {
                    UNREFERENCED_PARAMETER(y);

                    for (size_t j = 0; j < width; ++j)
                    {
                      XMVECTOR v = inPixels [j];

                      XMVECTOR r =
                        XMVectorScale (
                          XMVector3Transform (_ToLinear (v), c_fromXYZto709), 125.0f
                        );

                      outPixels [j] = XMVectorSetW (r, XMVectorGetW (v));
                    }
                  }, img )
                )
              )
            {
              temp_img.Release ();
            }
          }

          else if (avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_BT601)
          {
            if ( SUCCEEDED ( TransformImage (*temp_img.GetImages (),
                  [&](      XMVECTOR* outPixels,
                      const XMVECTOR* inPixels,
                            size_t    width,
                            size_t    y)
                  {
                    UNREFERENCED_PARAMETER(y);

                    for (size_t j = 0; j < width; ++j)
                    {
                      XMVECTOR v = inPixels [j];

                      XMVECTOR r =
                        XMVectorScale (
                          XMVector3Transform (_ToLinear (v), c_from601to709), 125.0f
                        );

                      outPixels [j] = XMVectorSetW (r, XMVectorGetW (v));
                    }
                  }, img )
                )
              )
            {
              temp_img.Release ();
            }
          }

          else if (avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_DCI_P3)
          {
            if ( SUCCEEDED ( TransformImage (*temp_img.GetImages (),
                  [&](      XMVECTOR* outPixels,
                      const XMVECTOR* inPixels,
                            size_t    width,
                            size_t    y)
                  {
                    UNREFERENCED_PARAMETER(y);

                    for (size_t j = 0; j < width; ++j)
                    {
                      XMVECTOR v = inPixels [j];

                      XMVECTOR r =
                        XMVectorScale (
                          XMVector3Transform (_ToLinear (v), c_fromDCIP3to709), 125.0f
                        );

                      outPixels [j] = XMVectorSetW (r, XMVectorGetW (v));
                    }
                  }, img )
                )
              )
            {
              temp_img.Release ();
            }
          }

          else if (avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_BT709 ||
                   avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_SRGB)
          {
            if (avif_decoder->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_PQ ||
                avif_decoder->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084 || hlg)
            {
              if ( SUCCEEDED ( TransformImage(*temp_img.GetImages (),
                    [&](      XMVECTOR* outPixels,
                        const XMVECTOR* inPixels,
                              size_t    width,
                              size_t    y)
                {
                  UNREFERENCED_PARAMETER(y);

                  for (size_t j = 0; j < width; ++j)
                  {
                    XMVECTOR v = inPixels[j];

                    XMVECTOR r =
                      XMVectorScale(
                        _ToLinear (v), 125.0f
                      );

                    outPixels[j] = XMVectorSetW (r, XMVectorGetW (v));
                  }
                }, img)
              )
                )
              {
                temp_img.Release ();
              }
            }
            else
            {
              std::swap(img, temp_img);
              temp_img.Release ();
            }
          }

          else
          {
            if (avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_UNSPECIFIED) {
              notices.push_back (ImGuiToast
                {
                  ImGuiToastType::Error,
                  10000,
                  "Unspecified AVIF Color Primaries: %d",
                  avif_decoder->image->transferCharacteristics
                }
              );
            }
            else if (avif_decoder->image->colorPrimaries != AVIF_COLOR_PRIMARIES_BT2100 &&
                avif_decoder->image->colorPrimaries != AVIF_COLOR_PRIMARIES_BT2020)
            {
              notices.push_back (ImGuiToast
                {
                  ImGuiToastType::Error,
                  15000,
                  "Unsupported AVIF Color Primaries: %d",
                  avif_decoder->image->colorPrimaries
                }
              );
            }
            //HDR 8-bpc is not handled correctly
            if (bpc == 8 && avif_decoder->image->colorPrimaries == AVIF_COLOR_PRIMARIES_UNSPECIFIED) {
              //for now treat it as SDR, but that's incorrect measure in long run
              std::swap(img, temp_img);
              temp_img.Release();
            }
            //everything that reached here is treated as HDR image
            else if ( SUCCEEDED ( TransformImage (*temp_img.GetImages (),
                  [&](      XMVECTOR* outPixels,
                      const XMVECTOR* inPixels,
                            size_t    width,
                            size_t    y)
                  {
                    UNREFERENCED_PARAMETER(y);

                    for (size_t j = 0; j < width; ++j)
                    {
                      XMVECTOR v = inPixels [j];

                      XMVECTOR r =
                        XMVector3Transform (_ToLinear (v), c_Bt2100toscRGB);

                      outPixels [j] = XMVectorSetW (r, XMVectorGetW (v));
                    }
                  }, img )
                )
              )
            {
              temp_img.Release ();
            }
          }
        }

        SK_avifRGBImageFreePixels     (                     &rgb);
      }

      SK_avifDecoderDestroy (avif_decoder);
    }
  }

#ifdef _M_X64
  if (decoder == ImageDecoder_JXL)
  {
    const jxl_api_s& jxl = _JXL ( );
    jxl_decoder_s    dec (jxl);

    if ( dec &&
         JXL_DEC_SUCCESS ==
           jxl.DecoderSubscribeEvents (dec.decoder, JXL_DEC_BASIC_INFO     |
                                                    JXL_DEC_COLOR_ENCODING |
                                                    JXL_DEC_FULL_IMAGE) )
    {
      JxlColorEncoding actual_encoding = { };

      JxlBasicInfo   info   = { };
      JxlPixelFormat format =
        { 4, JXL_TYPE_FLOAT, JXL_NATIVE_ENDIAN, 0 };

      const size_t bpp = sizeof (float) * format.num_channels;

      _ReadFile ( );

      jxl.DecoderSetInput   (dec.decoder, _scratchMemory.get (), _.getInitialSize ());
      jxl.DecoderCloseInput (dec.decoder);

      // The image decoded (scRGB, half floats), and whether it is HDR or of wide gamut
      auto _Finish = [&](void) -> bool
      {
        meta.format    = DXGI_FORMAT_R16G16B16A16_FLOAT;
        meta.width     = static_cast <size_t> (image.width);
        meta.height    = static_cast <size_t> (image.height);
        meta.depth     = 1;
        meta.arraySize = 1;
        meta.mipLevels = 1;
        meta.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;

        bool                  wcg = false;
        bool                  hdr = false;
        DirectX::ScratchImage scrgb;

        if (! _JXLToScRGB (img, actual_encoding, image.color_source, info.intensity_target, scrgb, wcg, hdr, true))
        {
          PLOG_ERROR << "Could not convert the JPEG XL image to scRGB";
          return false;
        }

        img = std::move (scrgb);

        // HDR only if it says so, or goes above SDR white; SDR images of colors outside of sRGB (below 0) are wide gamut
        //   SDR ones, as images of other formats converted to scRGB are (see color_convert.inl). Only if their own colors
        //     are wider than sRGB, though: values below 0 in an sRGB image are noise of its lossy (XYB) compression,
        //       chiefly in transparent pixels and around dark edges.
        const dynamic_range_s range =
          _JXLDynamicRange (image.color_source, info.intensity_target, wcg && _NeedsColorConversion (image.color_source), hdr);

        image.light_info.isHDR = range.hdr;
        image.is_hdr           = range.hdr;
        image.is_wcg           = range.wcg;

        return true;
      };

      for (;;)
      {
        JxlDecoderStatus status =
          jxl.DecoderProcessInput (dec.decoder);

        if (status == JXL_DEC_ERROR)
        {
          PLOG_ERROR << "Decoder error";
          break;
        }

        else if (status == JXL_DEC_NEED_MORE_INPUT)
        {
          PLOG_ERROR << "Error, already provided all input";
          break;
        }

        else if (status == JXL_DEC_BASIC_INFO)
        {
          if (JXL_DEC_SUCCESS != jxl.DecoderGetBasicInfo (dec.decoder, &info))
          {
            PLOG_ERROR << "JxlDecoderGetBasicInfo failed";
            break;
          }

          image.width  = static_cast <float> (info.xsize);
          image.height = static_cast <float> (info.ysize);

          jxl.RunnerSetThreads ( dec.runner,
            std::max (8U, jxl.RunnerSuggestThreads (info.xsize, info.ysize)) );
        }

        else if (status == JXL_DEC_COLOR_ENCODING)
        {
          _JXLReadColors (jxl, dec.decoder, image.color_source, actual_encoding);
        }

        else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
        {
          size_t buffer_size;
          if ( JXL_DEC_SUCCESS !=
                 jxl.DecoderImageOutBufferSize (dec.decoder, &format, &buffer_size) )
          {
            PLOG_ERROR << "JxlDecoderImageOutBufferSize failed";
            break;
          }

          if (buffer_size != image.width * image.height * bpp)
          {
            PLOG_ERROR << "Invalid out buffer size " << buffer_size << " " << (int)image.width * (int)image.height * bpp;
            break;
          }

          if (SUCCEEDED (img.Initialize2D (DXGI_FORMAT_R32G32B32A32_FLOAT, static_cast <size_t> (image.width),
                                                                           static_cast <size_t> (image.height), 1, 1)))
          {
            image.bpc      = info.bits_per_sample;
            image.channels = info.num_color_channels;

            if (JXL_DEC_SUCCESS != jxl.DecoderSetImageOutBuffer (dec.decoder, &format,
                                                                 img.GetPixels (),
                                                                 img.GetPixelsSize ()))
            {
              PLOG_ERROR << "JxlDecoderSetImageOutBuffer failed";
              break;
            }
          }
        }

        else if (status == JXL_DEC_FULL_IMAGE)
        {
          // An animation (not played: a thumbnail, or one that could not be): its first frame, as other animated
          //   images are shown then
          if (info.have_animation)
          {
            succeeded = _Finish ( );
            break;
          }
        }

        else if (status == JXL_DEC_SUCCESS)
        {
          succeeded = _Finish ( );
          break;
        }

        else
        {
          PLOG_ERROR << "Unknown decoder status";
          break;
        }
      }
    }
  }
#endif

  // Push the existing texture to a stack to be released after the frame
  //   Do this regardless of whether we could actually load the new cover or not
  if (image.pRawTexSRV.p != nullptr)
  {
    extern concurrency::concurrent_queue <IUnknown *> SKIF_ResourcesToFree;
    PLOG_VERBOSE << "SKIF_ResourcesToFree: Pushing " << image.pRawTexSRV.p << " to be released";;
    SKIF_ResourcesToFree.push (image.pRawTexSRV.p);
    image.pRawTexSRV.p = nullptr;
  }

  if (! succeeded)
    return false;

  // SDR images whose colors are not sRGB (wide gamut: Display P3, Adobe RGB...; see color_convert.inl): converted to scRGB
  //   (linear, unclamped half floats), which keeps their colors outside of sRGB. Drawn as any other SDR image is (the
  //     shaders take its values as linear, and keep the sign of those below 0), and made sRGB again to be copied or saved.
  //       Only the decoders that leave the colors as they are in the file: JPEG XL converts them itself, and the others
  //         are HDR or of fixed colors.
  if (! image.is_hdr && (decoder == ImageDecoder_WIC  || decoder == ImageDecoder_stbi ||
                         decoder == ImageDecoder_WebP || decoder == ImageDecoder_AVIF || decoder == ImageDecoder_PSD) &&
      DirectX::FormatDataType (img.GetMetadata ().format) == DirectX::FORMAT_TYPE_UNORM) // Not ones already converted (AVIF of 10+ bpc)
  {
    if (cmsHPROFILE source = _CreateSourceProfile (image.color_source))
    {
      const DXGI_FORMAT format = img.GetMetadata ().format;

      const cmsUInt32Number lcmsFormat =
        (format == DXGI_FORMAT_R8G8B8A8_UNORM     || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ? TYPE_RGBA_8  :
        (format == DXGI_FORMAT_B8G8R8A8_UNORM     || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
         format == DXGI_FORMAT_B8G8R8X8_UNORM     || format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) ? TYPE_BGRA_8  :
        (format == DXGI_FORMAT_R16G16B16A16_UNORM)                                              ? TYPE_RGBA_16 : 0;

      const DirectX::Image* in = img.GetImage (0, 0, 0);
      DirectX::ScratchImage wide;
      const DWORD           start = SKIF_Util_timeGetTime1 ();

      if (lcmsFormat != 0 && in != nullptr &&
          SUCCEEDED (wide.Initialize2D (DXGI_FORMAT_R16G16B16A16_FLOAT, in->width, in->height, 1, 1)) &&
          _ConvertToScRGB (source, lcmsFormat, in->pixels, in->rowPitch, wide.GetPixels (), wide.GetImage (0, 0, 0)->rowPitch,
                           static_cast <uint32_t> (in->width), static_cast <uint32_t> (in->height)))
      {
        // No alpha (X8): opaque
        if (format == DXGI_FORMAT_B8G8R8X8_UNORM || format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
        {
          const DirectX::Image* out = wide.GetImage (0, 0, 0);

          for (size_t y = 0; y < out->height; y++)
            for (size_t x = 0; x < out->width; x++)
              reinterpret_cast <uint16_t*> (out->pixels + y * out->rowPitch) [x * 4 + 3] = 0x3C00; // 1.0
        }

        std::swap (img, wide);
        meta         = img.GetMetadata ();
        image.is_wcg = true;

        PLOG_INFO << "[Image Processing] Converted the image's colors (" << _DescribeColorSource (image.color_source)
                  << ") to scRGB in " << (SKIF_Util_timeGetTime1 () - start) << " ms.";
      }

      else
      {
        PLOG_WARNING << "[Image Processing] Could not convert the image's colors (" << _DescribeColorSource (image.color_source)
                     << ", format " << static_cast <int> (format) << "): shown as sRGB";

        if (DirectX::MakeSRGB (format) != format && img.OverrideFormat (DirectX::MakeSRGB (format)))
          meta.format = DirectX::MakeSRGB (format);
      }

      cmsCloseProfile (source);
    }
  }

  // Exif orientation (JPEG, WebP: the formats whose Exif SKIV reads itself, _ReadColorSource): photos are stored as the
  //   camera's sensor read them, and their Orientation says how to turn (and mirror) them upright, which none of the
  //     decoders here does. Turned here, before their thumbnails and light levels. 5 and 7 are mirrored along a diagonal:
  //       DirectXTex (WIC's flip rotator) flips before it turns (checked with an image in each of the 8 orientations).
  if (const uint16_t orientation = image.color_source.exif_orientation;
      orientation >= 2 && orientation <= 8 && img.GetImageCount ( ) > 0 && ! DirectX::IsCompressed (meta.format))
  {
    using namespace DirectX;

    const TEX_FR_FLAGS flags =
      (orientation == 2) ? TEX_FR_FLIP_HORIZONTAL                                         :
      (orientation == 3) ? TEX_FR_ROTATE180                                               :
      (orientation == 4) ? TEX_FR_FLIP_VERTICAL                                           :
      (orientation == 5) ? static_cast <TEX_FR_FLAGS> (TEX_FR_ROTATE270 | TEX_FR_FLIP_HORIZONTAL) : // Transpose
      (orientation == 6) ? TEX_FR_ROTATE90                                                :
      (orientation == 7) ? static_cast <TEX_FR_FLAGS> (TEX_FR_ROTATE90  | TEX_FR_FLIP_HORIZONTAL) : // Transverse
                           TEX_FR_ROTATE270;

    ScratchImage turned;

    if (SUCCEEDED (FlipRotate (img.GetImages ( ), img.GetImageCount ( ), img.GetMetadata ( ), flags, turned)))
    {
      std::swap (img, turned);
      meta.width  = img.GetMetadata ( ).width;
      meta.height = img.GetMetadata ( ).height;

      // The size of the image a scaled down decode is of (see _LoadJPEGPreview), turned as well
      if (orientation >= 5)
        std::swap (image.source_size.x, image.source_size.y);

      PLOG_INFO << "[Image Processing] Turned the image upright (Exif orientation " << orientation << ")";
    }

    else
      PLOG_WARNING << "[Image Processing] Could not turn the image upright (Exif orientation " << orientation << ")";
  }

  DirectX::ScratchImage* pImg  =   &img;
  DirectX::ScratchImage   converted_img;

  // We don't want single-channel icons, so convert to RGBA
  if (meta.format == DXGI_FORMAT_R8_UNORM)
  {
    if (SUCCEEDED (DirectX::Convert (pImg->GetImages(), pImg->GetImageCount(), pImg->GetMetadata (), DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.0f, converted_img)))
    {
      meta =  converted_img.GetMetadata ();
      pImg = &converted_img;
    }
  }

#if 0
  // Downscale covers to 220x330, which will then be shown in horizon mode
  if (false)
  {
    size_t width  = 220;
    size_t height = 330;

    if (
      SUCCEEDED (
        DirectX::Resize (
          pImg->GetImages   (), pImg->GetImageCount (),
          pImg->GetMetadata (), width, height,
          DirectX::TEX_FILTER_FANT,
              converted_img
        )
      )
    )
    {
      meta =  converted_img.GetMetadata ();
      pImg = &converted_img;
    }
  }
#endif

  DirectX::ScratchImage thumb_img; // (A thumbnail: see below)

  auto pDevice =
    SKIF_D3D11_GetDevice ();

  if (! pDevice)
    return false;

  pRawTex2D        = nullptr;

  succeeded = false;

  // Light levels and gamut coverage: of HDR images, and of wide gamut SDR ones (scRGB as well, see color_convert.inl)
  if (image.is_hdr || image.is_wcg)
    _MeasureLight (*pImg, image);

  // A thumbnail only: scaled down (with its mipmaps) once its light levels were measured, on the image at its full size,
  //   as those of a full decode's thumbnail are (they set its tone mapping: the scaled down image's peaks are lower)
  DirectX::ScratchImage thumb_mips;

  if (request.thumbnailOnly && request.thumbnailSize > 0)
  {
    // The size of the image it is of (a JPEG decoded scaled down knows it already)
    if (image.source_size.x <= 0.0f || image.source_size.y <= 0.0f)
      image.source_size = ImVec2 (static_cast <float> (meta.width), static_cast <float> (meta.height));

    if (! _MakeThumbnail (*pImg, request.thumbnailSize, thumb_img))
    {
      PLOG_ERROR << "[Image Processing] Could not scale the image down to a thumbnail";
      return false;
    }

    pImg = (_MipmapThumbnail (thumb_img, thumb_mips)) ? &thumb_mips : &thumb_img;
    meta =  pImg->GetMetadata ();
  }

  HRESULT hr =
    DirectX::CreateTexture (pDevice, pImg->GetImages (), pImg->GetImageCount (), meta, (ID3D11Resource **)&pRawTex2D.p);

  if (SUCCEEDED (hr))
  {
    // The gamut coverage chart (drawn into by the shaders, in the Gamut Coverage visualization); thumbnails have none
    if ((image.is_hdr || image.is_wcg) && ! request.thumbnailOnly)
    {
      D3D11_TEXTURE2D_DESC
        texDesc            = { };
        texDesc.BindFlags  = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        texDesc.Format     = DXGI_FORMAT_R16G16B16A16_FLOAT;
        texDesc.SampleDesc = { .Count   = 1,
                               .Quality = 0 };
        texDesc.Usage      = D3D11_USAGE_DEFAULT;
        texDesc.ArraySize  = 1;
        texDesc.MipLevels  = 1; // The shader only ever writes to the top level (0 would allocate a full mip chain)
        texDesc.Width      = 1024;
        texDesc.Height     = 1024;

      // It is cleared on the main thread, as the image is taken (SKIV_ImageStore::TakeResult): not here, as the immediate
      //   context is not thread-safe, and the main thread renders with it meanwhile
      if (SUCCEEDED (pDevice->CreateTexture2D (&texDesc, nullptr, &pGamutCoverageTex2D.p)))
      {
        pDevice->CreateUnorderedAccessView (pGamutCoverageTex2D.p, nullptr, &image.pGamutCoverageUAV.p);
        pDevice->CreateShaderResourceView  (pGamutCoverageTex2D.p, nullptr, &image.pGamutCoverageSRV.p);
      }
    }

    // Remember HDR images read using the WIC encoder (not SDR ones converted to scRGB, above)
    if ((meta.format == DXGI_FORMAT_R16G16B16A16_FLOAT  ||
         meta.format == DXGI_FORMAT_R32G32B32A32_FLOAT) && decoder == ImageDecoder_WIC && ! image.is_wcg)
      image.light_info.isHDR = true;

    D3D11_SHADER_RESOURCE_VIEW_DESC
    srv_desc                           = { };
    srv_desc.Format                    = DXGI_FORMAT_UNKNOWN;
    srv_desc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels       = UINT_MAX;
    srv_desc.Texture2D.MostDetailedMip =  0;

    if (pRawTex2D.p != nullptr && SUCCEEDED (pDevice->CreateShaderResourceView (pRawTex2D.p, &srv_desc, &image.pRawTexSRV.p)))
    {
      DWORD post = SKIF_Util_timeGetTime1 ( );

      if (request.thumbnailOnly)
        PLOG_INFO << "[Image Processing] Made a thumbnail (" << meta.width << "x" << meta.height << ") in " << (post - pre) << " ms.";
      else
        PLOG_INFO << "[Image Processing] Processed image in " << (post - pre) << " ms.";

      // Update the image width/height
      image.width  = static_cast<float>(meta.width);
      image.height = static_cast<float>(meta.height);

      succeeded = true;
    }

    // SRV is holding a reference, this is not needed anymore.
    pRawTex2D           = nullptr;
    pGamutCoverageTex2D = nullptr;
  }

  // A thumbnail too, from the decoded image: made once the image is handed over (decoded), so that it does not wait for it
  if (succeeded && thumbnail != nullptr && request.thumbnailSize > 0 && ! request.thumbnailOnly)
  {
    thumbnail->file_info    = image.file_info;
    thumbnail->source_size  = ImVec2 (image.width, image.height);
    thumbnail->bpc          = image.bpc;
    thumbnail->channels     = image.channels;
    thumbnail->not_hdr      = image.not_hdr;
    thumbnail->is_hdr       = image.is_hdr;
    thumbnail->is_wcg       = image.is_wcg;
    thumbnail->is_dds       = image.is_dds;
    thumbnail->dds          = image.dds;
    thumbnail->light_info   = image.light_info;
    thumbnail->colorimetry  = image.colorimetry; // (Its gamut coverage, for the details of an image loading)
    thumbnail->color_source = image.color_source;

    if (request.decoded)
      request.decoded ( ); // (image is no longer ours)

    const DWORD start = SKIF_Util_timeGetTime1 ( );

    if (_MakeThumbnail (*pImg, request.thumbnailSize, thumb_img) && _CreateThumbnailTexture (pDevice, thumb_img, *thumbnail))
      PLOG_INFO << "[Image Processing] Made a thumbnail (" << thumb_img.GetMetadata ().width << "x" << thumb_img.GetMetadata ().height
                << ") in " << (SKIF_Util_timeGetTime1 ( ) - start) << " ms.";
    else
      PLOG_WARNING << "[Image Processing] Could not make a thumbnail of the image";
  }

  return succeeded;
};

#pragma endregion

bool
SKIV_DecodeImage (const SKIV_DecodeRequest& request, image_s& image, std::vector <ImGuiToast>& notices, image_s* thumbnail)
{
  image.file_info.path      = request.path;
  image.file_info.path_utf8 = SK_WideCharToUTF8 (request.path);
  image.file_info.size      = SK_File_GetSize   (request.path.c_str ());

  return
    _DecodeImage (image, request, notices, thumbnail);
}

#pragma region Colors

// The color code of the decoding (color_source.inl, color_convert.inl), for the viewer

std::string SKIV_DescribeColorSource         (const color_source_s& cs) { return _DescribeColorSource         (cs); }
std::string SKIV_DescribeColorSourceInDetail (const color_source_s& cs) { return _DescribeColorSourceInDetail (cs); }

// Saves a wide gamut SDR image (scRGB, as captured with SKIV_CaptureImage's scRGB) in its own colors: those of the file
//   it was loaded from (its ICC profile, or one made of its cICP, Exif...), of 8 bpc, the profile embedded in the file:
//     PNG (iCCP) and JPEG (APP2). Other formats (WIC cannot embed one), or colors with no profile: sRGB, the colors outside
//       of it clipped (SKIV_Image_SaveToDisk_SDR).
HRESULT
SKIV_Image_SaveWideGamutSDR (const DirectX::Image& scrgb, const wchar_t* path, const color_source_s& cs)
{
  const wchar_t* ext  = PathFindExtensionW (path);
  const bool     png  = (ext != nullptr && _wcsicmp (ext, L".png")  == 0),
                 jpeg = (ext != nullptr && (_wcsicmp (ext, L".jpg") == 0 || _wcsicmp (ext, L".jpeg") == 0));

  std::unique_ptr <void, decltype (&cmsCloseProfile)> target (
    (png || jpeg) ? _CreateSourceProfile (cs) : nullptr, &cmsCloseProfile);

  auto _AsSRGB = [&](void) -> HRESULT
  {
    DirectX::ScratchImage srgb;
    HRESULT hr = DirectX::Convert (scrgb, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DirectX::TEX_FILTER_DEFAULT, 0.0f, srgb);
    return FAILED (hr) ? hr : SKIV_Image_SaveToDisk_SDR (*srgb.GetImages ( ), path, false);
  };

  if (target == nullptr)
  {
    PLOG_INFO << "Saving the wide gamut image as sRGB (" << ((png || jpeg) ? "its colors have no profile" : "the format cannot have an ICC profile") << ")";
    return _AsSRGB ( );
  }

  // The profile in the file: the file's own, if its colors are those of its ICC profile; otherwise one made of them
  std::vector <uint8_t> icc;

  if (! cs.icc.empty ( ) && ! cs.icc_has_cicp && ! (cs.has_cicp && cs.cicp_first))
    icc = cs.icc;

  else
  {
    // Its description: its colors, as the details panel names them ("Display P3, sRGB", "Adobe RGB (1998)", ...)
    std::string name = _DescribeColorSource (cs);

    if      (name.rfind ("cICP: ", 0) == 0)            name = name.substr (6);
    else if (name.find  ("Adobe RGB") != name.npos)     name = "Adobe RGB (1998)";

    if (cmsMLU* desc = cmsMLUalloc (nullptr, 1))
    {
      cmsMLUsetASCII (desc, "en", "US", name.c_str ( ));
      cmsWriteTag    (target.get ( ), cmsSigProfileDescriptionTag, desc);
      cmsMLUfree     (desc);
    }

    cmsUInt32Number size = 0;

    if (cmsSaveProfileToMem (target.get ( ), nullptr, &size) && size > 0)
    {
      icc.resize (size);
      cmsSaveProfileToMem (target.get ( ), icc.data ( ), &size);
    }
  }

  // scRGB to its colors, 8 bpc
  DirectX::ScratchImage encoded;
  cmsHPROFILE           scrgbProfile = _CreateScRGBProfile ( );
  cmsHTRANSFORM         transform    = (scrgbProfile == nullptr) ? nullptr :
    cmsCreateTransform (scrgbProfile, TYPE_RGBA_HALF_FLT, target.get ( ), TYPE_RGBA_8, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_COPY_ALPHA | cmsFLAGS_NOCACHE);

  if (scrgbProfile != nullptr)
    cmsCloseProfile (scrgbProfile);

  if (transform == nullptr || icc.empty ( ) || scrgb.format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
      FAILED (encoded.Initialize2D (DXGI_FORMAT_R8G8B8A8_UNORM, scrgb.width, scrgb.height, 1, 1)))
  {
    if (transform != nullptr)
      cmsDeleteTransform (transform);

    PLOG_WARNING << "Could not convert the wide gamut image to its colors: saving it as sRGB";
    return _AsSRGB ( );
  }

  const DirectX::Image* out = encoded.GetImage (0, 0, 0);

  _ForRows (static_cast <uint32_t> (scrgb.height), [&](uint32_t first, uint32_t last)
  {
    for (uint32_t y = first; y < last; y++)
      cmsDoTransform (transform, scrgb.pixels + y * scrgb.rowPitch, out->pixels + y * out->rowPitch, static_cast <cmsUInt32Number> (scrgb.width));
  });

  cmsDeleteTransform (transform);

  // Written by WIC (as sRGB), then given its profile instead
  HRESULT hr = SKIV_Image_SaveToDisk_SDR (*out, path, false);

  if (FAILED (hr))
    return hr;

  std::vector <uint8_t> file;
  {
    std::ifstream stream (std::filesystem::path (path), std::ios::binary);
    file.assign ((std::istreambuf_iterator <char> (stream)), std::istreambuf_iterator <char> ( ));
  }

  if (! (png ? _EmbedICCInPNG (file, icc) : _EmbedICCInJPEG (file, icc)))
  {
    PLOG_WARNING << "Could not embed the ICC profile: saving the wide gamut image as sRGB";
    return _AsSRGB ( );
  }

  {
    std::ofstream stream (std::filesystem::path (path), std::ios::binary | std::ios::trunc);
    stream.write (reinterpret_cast <const char*> (file.data ( )), static_cast <std::streamsize> (file.size ( )));

    if (! stream)
      return E_FAIL;
  }

  PLOG_INFO << "Saved the wide gamut image in its own colors (" << _DescribeColorSource (cs) << "), with an ICC profile of "
            << icc.size ( ) << " bytes";
  return S_OK;
}

#pragma endregion
