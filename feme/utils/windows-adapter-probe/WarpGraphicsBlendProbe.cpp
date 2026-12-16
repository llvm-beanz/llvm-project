//===- WarpGraphicsBlendProbe.cpp - Output-merger probe cases -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of blending, logic ops, multiple render targets,
// render-target views of subresources and render-target format conversion,
// shared by the owned and stock WARP probes. Pixel shaders write root
// constants, and scissors confine each case to known pixels, so every
// expected texel comes from an analytic model of the D3D12 output merger and
// an independent format packer.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsBlendMode(const wchar_t *Mode);
HRESULT exerciseGraphicsBlend(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix);

namespace {
HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

HRESULT pass(const std::string &Name, HRESULT Result) {
  if (SUCCEEDED(Result))
    std::printf("Graphics %s PASS\n", Name.c_str());
  return Result;
}

std::uint32_t bits(float F) {
  std::uint32_t B;
  std::memcpy(&B, &F, 4);
  return B;
}

float real(std::uint32_t B) {
  float F;
  std::memcpy(&F, &B, 4);
  return F;
}

// Four raw shader-output components.
struct Value {
  std::array<std::uint32_t, 4> Bits{};
  static Value f(float X, float Y, float Z, float W) {
    return {{bits(X), bits(Y), bits(Z), bits(W)}};
  }
  static Value u(std::uint32_t X, std::uint32_t Y, std::uint32_t Z,
                 std::uint32_t W) {
    return {{X, Y, Z, W}};
  }
  static Value i(std::int32_t X, std::int32_t Y, std::int32_t Z,
                 std::int32_t W) {
    return {{std::uint32_t(X), std::uint32_t(Y), std::uint32_t(Z),
             std::uint32_t(W)}};
  }
  float operator[](unsigned C) const { return real(Bits[C]); }
};

//===----------------------------------------------------------------------===//
// Format model.
//===----------------------------------------------------------------------===//

enum class Kind { Unorm, Snorm, Uint, Sint, Float, Srgb, SharedExp };

struct Channel {
  unsigned Source; // 0-3 for R, G, B, A.
  unsigned Offset;
  unsigned Bits;
};

struct FormatInfo {
  DXGI_FORMAT Format;
  const char *Name;
  Kind K;
  unsigned Bytes;
  std::vector<Channel> Channels;
};

std::vector<Channel> rgba(unsigned R, unsigned G = 0, unsigned B = 0,
                          unsigned A = 0) {
  std::vector<Channel> Out;
  unsigned Offset = 0;
  for (unsigned C = 0; C < 4; ++C) {
    unsigned W = C == 0 ? R : C == 1 ? G : C == 2 ? B : A;
    if (!W)
      break;
    Out.push_back({C, Offset, W});
    Offset += W;
  }
  return Out;
}

// Every render-target format stock WARP reports, less video formats.
const std::vector<FormatInfo> &targetFormats() {
  static const std::vector<FormatInfo> Formats = {
      {DXGI_FORMAT_R32G32B32A32_FLOAT, "R32G32B32A32_FLOAT", Kind::Float, 16,
       rgba(32, 32, 32, 32)},
      {DXGI_FORMAT_R32G32B32A32_UINT, "R32G32B32A32_UINT", Kind::Uint, 16,
       rgba(32, 32, 32, 32)},
      {DXGI_FORMAT_R32G32B32A32_SINT, "R32G32B32A32_SINT", Kind::Sint, 16,
       rgba(32, 32, 32, 32)},
      {DXGI_FORMAT_R32G32B32_FLOAT, "R32G32B32_FLOAT", Kind::Float, 12,
       rgba(32, 32, 32)},
      {DXGI_FORMAT_R32G32B32_UINT, "R32G32B32_UINT", Kind::Uint, 12,
       rgba(32, 32, 32)},
      {DXGI_FORMAT_R32G32B32_SINT, "R32G32B32_SINT", Kind::Sint, 12,
       rgba(32, 32, 32)},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", Kind::Float, 8,
       rgba(16, 16, 16, 16)},
      {DXGI_FORMAT_R16G16B16A16_UNORM, "R16G16B16A16_UNORM", Kind::Unorm, 8,
       rgba(16, 16, 16, 16)},
      {DXGI_FORMAT_R16G16B16A16_UINT, "R16G16B16A16_UINT", Kind::Uint, 8,
       rgba(16, 16, 16, 16)},
      {DXGI_FORMAT_R16G16B16A16_SNORM, "R16G16B16A16_SNORM", Kind::Snorm, 8,
       rgba(16, 16, 16, 16)},
      {DXGI_FORMAT_R16G16B16A16_SINT, "R16G16B16A16_SINT", Kind::Sint, 8,
       rgba(16, 16, 16, 16)},
      {DXGI_FORMAT_R32G32_FLOAT, "R32G32_FLOAT", Kind::Float, 8, rgba(32, 32)},
      {DXGI_FORMAT_R32G32_UINT, "R32G32_UINT", Kind::Uint, 8, rgba(32, 32)},
      {DXGI_FORMAT_R32G32_SINT, "R32G32_SINT", Kind::Sint, 8, rgba(32, 32)},
      {DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_UNORM", Kind::Unorm, 4,
       rgba(10, 10, 10, 2)},
      {DXGI_FORMAT_R10G10B10A2_UINT, "R10G10B10A2_UINT", Kind::Uint, 4,
       rgba(10, 10, 10, 2)},
      {DXGI_FORMAT_R11G11B10_FLOAT, "R11G11B10_FLOAT", Kind::Float, 4,
       rgba(11, 11, 10)},
      {DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", Kind::Unorm, 4,
       rgba(8, 8, 8, 8)},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB", Kind::Srgb, 4,
       rgba(8, 8, 8, 8)},
      {DXGI_FORMAT_R8G8B8A8_UINT, "R8G8B8A8_UINT", Kind::Uint, 4,
       rgba(8, 8, 8, 8)},
      {DXGI_FORMAT_R8G8B8A8_SNORM, "R8G8B8A8_SNORM", Kind::Snorm, 4,
       rgba(8, 8, 8, 8)},
      {DXGI_FORMAT_R8G8B8A8_SINT, "R8G8B8A8_SINT", Kind::Sint, 4,
       rgba(8, 8, 8, 8)},
      {DXGI_FORMAT_R16G16_FLOAT, "R16G16_FLOAT", Kind::Float, 4, rgba(16, 16)},
      {DXGI_FORMAT_R16G16_UNORM, "R16G16_UNORM", Kind::Unorm, 4, rgba(16, 16)},
      {DXGI_FORMAT_R16G16_UINT, "R16G16_UINT", Kind::Uint, 4, rgba(16, 16)},
      {DXGI_FORMAT_R16G16_SNORM, "R16G16_SNORM", Kind::Snorm, 4, rgba(16, 16)},
      {DXGI_FORMAT_R16G16_SINT, "R16G16_SINT", Kind::Sint, 4, rgba(16, 16)},
      {DXGI_FORMAT_R32_FLOAT, "R32_FLOAT", Kind::Float, 4, rgba(32)},
      {DXGI_FORMAT_R32_UINT, "R32_UINT", Kind::Uint, 4, rgba(32)},
      {DXGI_FORMAT_R32_SINT, "R32_SINT", Kind::Sint, 4, rgba(32)},
      {DXGI_FORMAT_R8G8_UNORM, "R8G8_UNORM", Kind::Unorm, 2, rgba(8, 8)},
      {DXGI_FORMAT_R8G8_UINT, "R8G8_UINT", Kind::Uint, 2, rgba(8, 8)},
      {DXGI_FORMAT_R8G8_SNORM, "R8G8_SNORM", Kind::Snorm, 2, rgba(8, 8)},
      {DXGI_FORMAT_R8G8_SINT, "R8G8_SINT", Kind::Sint, 2, rgba(8, 8)},
      {DXGI_FORMAT_R16_FLOAT, "R16_FLOAT", Kind::Float, 2, rgba(16)},
      {DXGI_FORMAT_R16_UNORM, "R16_UNORM", Kind::Unorm, 2, rgba(16)},
      {DXGI_FORMAT_R16_UINT, "R16_UINT", Kind::Uint, 2, rgba(16)},
      {DXGI_FORMAT_R16_SNORM, "R16_SNORM", Kind::Snorm, 2, rgba(16)},
      {DXGI_FORMAT_R16_SINT, "R16_SINT", Kind::Sint, 2, rgba(16)},
      {DXGI_FORMAT_R8_UNORM, "R8_UNORM", Kind::Unorm, 1, rgba(8)},
      {DXGI_FORMAT_R8_UINT, "R8_UINT", Kind::Uint, 1, rgba(8)},
      {DXGI_FORMAT_R8_SNORM, "R8_SNORM", Kind::Snorm, 1, rgba(8)},
      {DXGI_FORMAT_R8_SINT, "R8_SINT", Kind::Sint, 1, rgba(8)},
      {DXGI_FORMAT_A8_UNORM, "A8_UNORM", Kind::Unorm, 1, {{3, 0, 8}}},
      {DXGI_FORMAT_R9G9B9E5_SHAREDEXP, "R9G9B9E5_SHAREDEXP", Kind::SharedExp, 4,
       rgba(9, 9, 9)},
      {DXGI_FORMAT_B5G6R5_UNORM,
       "B5G6R5_UNORM",
       Kind::Unorm,
       2,
       {{2, 0, 5}, {1, 5, 6}, {0, 11, 5}}},
      {DXGI_FORMAT_B5G5R5A1_UNORM,
       "B5G5R5A1_UNORM",
       Kind::Unorm,
       2,
       {{2, 0, 5}, {1, 5, 5}, {0, 10, 5}, {3, 15, 1}}},
      {DXGI_FORMAT_B8G8R8A8_UNORM,
       "B8G8R8A8_UNORM",
       Kind::Unorm,
       4,
       {{2, 0, 8}, {1, 8, 8}, {0, 16, 8}, {3, 24, 8}}},
      {DXGI_FORMAT_B8G8R8X8_UNORM,
       "B8G8R8X8_UNORM",
       Kind::Unorm,
       4,
       {{2, 0, 8}, {1, 8, 8}, {0, 16, 8}}},
      {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
       "B8G8R8A8_UNORM_SRGB",
       Kind::Srgb,
       4,
       {{2, 0, 8}, {1, 8, 8}, {0, 16, 8}, {3, 24, 8}}},
      {DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
       "B8G8R8X8_UNORM_SRGB",
       Kind::Srgb,
       4,
       {{2, 0, 8}, {1, 8, 8}, {0, 16, 8}}},
      {DXGI_FORMAT_B4G4R4A4_UNORM,
       "B4G4R4A4_UNORM",
       Kind::Unorm,
       2,
       {{2, 0, 4}, {1, 4, 4}, {0, 8, 4}, {3, 12, 4}}},
      {DXGI_FORMAT_A4B4G4R4_UNORM,
       "A4B4G4R4_UNORM",
       Kind::Unorm,
       2,
       {{3, 0, 4}, {2, 4, 4}, {1, 8, 4}, {0, 12, 4}}},
  };
  return Formats;
}

const FormatInfo &formatInfo(DXGI_FORMAT Format) {
  for (const auto &F : targetFormats())
    if (F.Format == Format)
      return F;
  std::fprintf(stderr, "Unmodelled format %u\n", Format);
  std::abort();
}

bool isInteger(const FormatInfo &F) {
  return F.K == Kind::Uint || F.K == Kind::Sint;
}

// A finite float rounded to nearest even into an IEEE-style small float
// with \p Man mantissa bits and a five-bit exponent; unsigned forms take
// negative values to zero.
std::uint32_t smallFloat(float F, unsigned Man, bool Signed) {
  std::uint32_t Sign = 0;
  double A = F;
  if (std::signbit(A)) {
    if (!Signed)
      return 0;
    Sign = 1u << (Man + 5);
    A = -A;
  }
  if (A == 0)
    return Sign;
  int E;
  std::frexp(A, &E);
  int Exp = E - 1;
  constexpr int Bias = 15;
  if (Exp < 1 - Bias)
    return Sign | std::uint32_t(
                      Man == 10 ? std::nearbyint(std::ldexp(A, Bias - 1 + Man))
                                : std::trunc(std::ldexp(A, Bias - 1 + Man)));
  // Stock rounds half floats to nearest even but truncates the 11- and
  // 10-bit forms.
  double M = std::ldexp(A, int(Man) - Exp);
  M = Man == 10 ? std::nearbyint(M) : std::trunc(M);
  if (M == std::ldexp(1.0, Man + 1)) {
    ++Exp;
    M /= 2;
  }
  return Sign | (std::uint32_t(Exp + Bias) << Man) |
         (std::uint32_t(M) - (1u << Man));
}

double fromSmallFloat(std::uint32_t Raw, unsigned Man, bool Signed) {
  double Sign = Signed && (Raw >> (Man + 5)) & 1 ? -1 : 1;
  unsigned Exp = (Raw >> Man) & 31, M = Raw & ((1u << Man) - 1);
  if (!Exp)
    return Sign * std::ldexp(double(M), -14 - int(Man));
  return Sign * std::ldexp(1.0 + std::ldexp(double(M), -int(Man)), Exp - 15);
}

double srgbEncode(double L) {
  L = std::clamp(L, 0.0, 1.0);
  return L <= 0.0031308 ? L * 12.92 : 1.055 * std::pow(L, 1 / 2.4) - 0.055;
}

double srgbDecode(double S) {
  return S <= 0.04045 ? S / 12.92 : std::pow((S + 0.055) / 1.055, 2.4);
}

// One channel of \p V packed for \p F; out-of-range integers clamp.
std::uint64_t encodeChannel(const FormatInfo &F, const Channel &C,
                            const Value &V) {
  std::uint32_t Raw = V.Bits[C.Source];
  std::uint64_t Max = (std::uint64_t(1) << C.Bits) - 1;
  Kind K = F.K == Kind::Srgb && C.Source == 3 ? Kind::Unorm : F.K;
  switch (K) {
  case Kind::Unorm:
  case Kind::Srgb: {
    double X = std::isnan(V[C.Source]) ? 0.0 : V[C.Source];
    X = std::clamp(X, 0.0, 1.0);
    if (K == Kind::Srgb)
      X = srgbEncode(X);
    return std::uint64_t(std::nearbyint(X * double(Max)));
  }
  case Kind::Snorm: {
    double X = std::isnan(V[C.Source]) ? 0.0 : V[C.Source];
    double Scale = double(Max >> 1);
    auto Code = std::int64_t(std::nearbyint(std::clamp(X, -1.0, 1.0) * Scale));
    return std::uint64_t(Code) & Max;
  }
  case Kind::Uint:
    return std::min<std::uint64_t>(Raw, Max);
  case Kind::Sint: {
    std::int64_t Lo = -(std::int64_t(1) << (C.Bits - 1)), Hi = -Lo - 1;
    return std::uint64_t(std::clamp<std::int64_t>(std::int32_t(Raw), Lo, Hi)) &
           Max;
  }
  case Kind::Float:
    if (C.Bits == 32)
      return Raw;
    return smallFloat(V[C.Source], C.Bits == 16 ? 10 : C.Bits - 5,
                      C.Bits == 16);
  case Kind::SharedExp:
    break;
  }
  return 0;
}

// The D3D shared-exponent encoding: nine-bit mantissas under one five-bit
// exponent, each mantissa rounded to nearest.
std::uint32_t sharedExp(const Value &V) {
  constexpr double MaxValue = 511.0 / 512.0 * 65536.0;
  double C[3];
  for (unsigned I = 0; I < 3; ++I)
    C[I] = std::isnan(V[I]) ? 0.0 : std::clamp<double>(V[I], 0.0, MaxValue);
  double Largest = std::max({C[0], C[1], C[2]});
  int Exp = std::max(-16, int(std::floor(std::log2(Largest)))) + 16;
  if (Largest == 0)
    Exp = 0;
  double Denom = std::ldexp(1.0, Exp - 15 - 9);
  if (std::floor(Largest / Denom + 0.5) == 512) {
    Denom *= 2;
    ++Exp;
  }
  std::uint32_t Out = std::uint32_t(Exp) << 27;
  for (unsigned I = 0; I < 3; ++I)
    Out |= std::uint32_t(std::floor(C[I] / Denom + 0.5)) << (9 * I);
  return Out;
}

struct Texel {
  std::array<unsigned char, 16> Bytes{};
  std::array<unsigned char, 16> Mask{};
};

void putBits(std::array<unsigned char, 16> &Out, unsigned Offset,
             unsigned Count, std::uint64_t Value) {
  for (unsigned I = 0; I < Count; ++I)
    if ((Value >> I) & 1)
      Out[(Offset + I) / 8] |= 1u << ((Offset + I) % 8);
}

// The stored texel for shader output \p V; the mask covers modelled bits.
Texel pack(const FormatInfo &F, const Value &V) {
  Texel T;
  if (F.K == Kind::SharedExp) {
    putBits(T.Bytes, 0, 32, sharedExp(V));
    putBits(T.Mask, 0, 32, 0xffffffffu);
    return T;
  }
  for (const auto &C : F.Channels) {
    putBits(T.Bytes, C.Offset, C.Bits, encodeChannel(F, C, V));
    putBits(T.Mask, C.Offset, C.Bits, ~std::uint64_t(0));
  }
  return T;
}

std::uint64_t getBits(const unsigned char *In, unsigned Offset,
                      unsigned Count) {
  std::uint64_t Out = 0;
  for (unsigned I = 0; I < Count; ++I)
    if ((In[(Offset + I) / 8] >> ((Offset + I) % 8)) & 1)
      Out |= std::uint64_t(1) << I;
  return Out;
}

// The value a blend reads back from a stored texel of a normalized or float
// format; absent channels read 0 (alpha 1).
std::array<double, 4> unpack(const FormatInfo &F, const Texel &T) {
  std::array<double, 4> Out{0, 0, 0, 1};
  for (const auto &C : F.Channels) {
    std::uint64_t Raw = getBits(T.Bytes.data(), C.Offset, C.Bits);
    double Max = double((std::uint64_t(1) << C.Bits) - 1);
    Kind K = F.K == Kind::Srgb && C.Source == 3 ? Kind::Unorm : F.K;
    switch (K) {
    case Kind::Unorm:
      Out[C.Source] = Raw / Max;
      break;
    case Kind::Srgb:
      Out[C.Source] = srgbDecode(Raw / Max);
      break;
    case Kind::Snorm: {
      std::int64_t Code = std::int64_t(Raw << (64 - C.Bits)) >> (64 - C.Bits);
      Out[C.Source] = std::max(-1.0, Code / std::floor(Max / 2));
      break;
    }
    case Kind::Float:
      Out[C.Source] =
          C.Bits == 32
              ? real(std::uint32_t(Raw))
              : fromSmallFloat(std::uint32_t(Raw),
                               C.Bits == 16 ? 10 : C.Bits - 5, C.Bits == 16);
      break;
    default:
      break;
    }
  }
  return Out;
}

std::string hex(const unsigned char *Bytes, unsigned Count) {
  std::string Out;
  char Buffer[4];
  for (unsigned I = Count; I-- > 0;) {
    std::snprintf(Buffer, sizeof(Buffer), "%02x", Bytes[I]);
    Out += Buffer;
  }
  return Out;
}

// One copied-back subresource with tightly packed rows; 3D subresources
// stack their slices.
struct Plane {
  std::vector<unsigned char> Bytes;
  UINT Width = 0, Height = 0, Depth = 1;
  UINT64 RowBytes = 0;
  const unsigned char *at(UINT X, UINT Y, UINT Z, unsigned Size) const {
    return Bytes.data() + (Z * Height + Y) * RowBytes + X * Size;
  }
};

using TexelOracle = Texel (*)(UINT, UINT, UINT, const void *);

// Compares every texel of \p Got with \p Want(X, Y, Z) under its mask.
template <typename Fn>
HRESULT compare(const std::string &Name, const FormatInfo &F, const Plane &Got,
                Fn Want) {
  unsigned Mismatches = 0;
  for (UINT Z = 0; Z < Got.Depth; ++Z)
    for (UINT Y = 0; Y < Got.Height; ++Y)
      for (UINT X = 0; X < Got.Width; ++X) {
        Texel W = Want(X, Y, Z);
        const unsigned char *G = Got.at(X, Y, Z, F.Bytes);
        bool Same = true;
        for (unsigned I = 0; I < F.Bytes; ++I)
          Same &= ((G[I] ^ W.Bytes[I]) & W.Mask[I]) == 0;
        if (!Same && ++Mismatches <= 8)
          std::fprintf(stderr, "%s %s (%u,%u,%u): got %s expected %s\n",
                       Name.c_str(), F.Name, X, Y, Z, hex(G, F.Bytes).c_str(),
                       hex(W.Bytes.data(), F.Bytes).c_str());
      }
  if (Mismatches) {
    std::fprintf(stderr, "%s %s: %u mismatched texels\n", Name.c_str(), F.Name,
                 Mismatches);
    return E_FAIL;
  }
  return S_OK;
}

//===----------------------------------------------------------------------===//
// Device plumbing.
//===----------------------------------------------------------------------===//

HRESULT waitForQueue(ID3D12Device *Device, ID3D12CommandQueue *Queue) {
  ComPtr<ID3D12Fence> Fence;
  HRESULT Result =
      Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence));
  if (FAILED(Result))
    return check("CreateFence", Result);
  Result = Queue->Signal(Fence.Get(), 1);
  if (FAILED(Result))
    return check("Signal", Result);
  HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!Event)
    return check("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
  Result = Fence->SetEventOnCompletion(1, Event);
  if (SUCCEEDED(Result) && WaitForSingleObject(Event, 60000) != WAIT_OBJECT_0)
    Result = E_FAIL;
  CloseHandle(Event);
  if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
    Result = E_FAIL;
  return check("Wait for blend queue", Result);
}

HRESULT createBuffer(ID3D12Device *Device, D3D12_HEAP_TYPE Heap, UINT64 Bytes,
                     D3D12_RESOURCE_STATES State, ComPtr<ID3D12Resource> &Out,
                     D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_HEAP_PROPERTIES Properties{Heap};
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  Desc.Width = Bytes;
  Desc.Height = 1;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  Desc.Flags = Flags;
  return Device->CreateCommittedResource(&Properties, D3D12_HEAP_FLAG_NONE,
                                         &Desc, State, nullptr,
                                         IID_PPV_ARGS(&Out));
}

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  // Thirty-two root constants at b0: the shaders' V[8].
  ComPtr<ID3D12RootSignature> Root;
  std::wstring Prefix;
  std::deque<std::vector<unsigned char>> Blobs;

  // Loads <Prefix>-<Entry>.dxil.
  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    std::vector<unsigned char> Bytes;
    unsigned char Buffer[4096];
    size_t Read;
    while ((Read = std::fread(Buffer, 1, sizeof(Buffer), Input)) != 0)
      Bytes.insert(Bytes.end(), Buffer, Buffer + Read);
    std::fclose(Input);
    if (Bytes.empty())
      return check("Read shader", E_FAIL);
    Blobs.push_back(std::move(Bytes));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }
};

HRESULT createRoot(Context &Ctx) {
  D3D12_ROOT_PARAMETER Constants{};
  Constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Constants.Constants = {0, 0, 32};
  Constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC Desc{1, &Constants};
  ComPtr<ID3DBlob> Blob, Error;
  HRESULT Result =
      check("Serialize blend root",
            D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                        &Blob, &Error));
  if (FAILED(Result))
    return Result;
  return check("Create blend root",
               Ctx.Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                               Blob->GetBufferSize(),
                                               IID_PPV_ARGS(&Ctx.Root)));
}

D3D12_RENDER_TARGET_BLEND_DESC
opaque(UINT8 Mask = D3D12_COLOR_WRITE_ENABLE_ALL) {
  D3D12_RENDER_TARGET_BLEND_DESC Desc{};
  Desc.SrcBlend = Desc.SrcBlendAlpha = D3D12_BLEND_ONE;
  Desc.DestBlend = Desc.DestBlendAlpha = D3D12_BLEND_ZERO;
  Desc.BlendOp = Desc.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  Desc.LogicOp = D3D12_LOGIC_OP_NOOP;
  Desc.RenderTargetWriteMask = Mask;
  return Desc;
}

D3D12_RENDER_TARGET_BLEND_DESC
blending(D3D12_BLEND Src, D3D12_BLEND Dst, D3D12_BLEND_OP Op,
         D3D12_BLEND SrcAlpha = D3D12_BLEND_ONE,
         D3D12_BLEND DstAlpha = D3D12_BLEND_ZERO,
         D3D12_BLEND_OP AlphaOp = D3D12_BLEND_OP_ADD) {
  D3D12_RENDER_TARGET_BLEND_DESC Desc = opaque();
  Desc.BlendEnable = TRUE;
  Desc.SrcBlend = Src;
  Desc.DestBlend = Dst;
  Desc.BlendOp = Op;
  Desc.SrcBlendAlpha = SrcAlpha;
  Desc.DestBlendAlpha = DstAlpha;
  Desc.BlendOpAlpha = AlphaOp;
  return Desc;
}

D3D12_RENDER_TARGET_BLEND_DESC logic(D3D12_LOGIC_OP Op) {
  D3D12_RENDER_TARGET_BLEND_DESC Desc = opaque();
  Desc.LogicOpEnable = TRUE;
  Desc.LogicOp = Op;
  return Desc;
}

struct PipelineShape {
  const wchar_t *PS = L"FloatPS";
  std::vector<DXGI_FORMAT> Formats{DXGI_FORMAT_R32G32B32A32_FLOAT};
  D3D12_BLEND_DESC Blend{};
  UINT SampleMask = UINT_MAX;
  PipelineShape() {
    for (auto &Target : Blend.RenderTarget)
      Target = opaque();
  }
};

HRESULT createPipeline(Context &Ctx, const PipelineShape &Shape,
                       ComPtr<ID3D12PipelineState> &Pipeline,
                       bool Quiet = false) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
  Desc.pRootSignature = Ctx.Root.Get();
  HRESULT Result = Ctx.shader(L"FullVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(Shape.PS, Desc.PS);
  if (FAILED(Result))
    return Result;
  Desc.BlendState = Shape.Blend;
  Desc.SampleMask = Shape.SampleMask;
  Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  Desc.RasterizerState.DepthClipEnable = TRUE;
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  Desc.NumRenderTargets = UINT(Shape.Formats.size());
  for (size_t I = 0; I < Shape.Formats.size(); ++I)
    Desc.RTVFormats[I] = Shape.Formats[I];
  Desc.SampleDesc.Count = 1;
  Result =
      Ctx.Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&Pipeline));
  return Quiet ? Result : check("Create blend pipeline", Result);
}

D3D12_RESOURCE_DESC textureDesc(
    DXGI_FORMAT Format, UINT64 Width, UINT Height = 1, UINT16 DepthOrArray = 1,
    UINT16 Mips = 1,
    D3D12_RESOURCE_DIMENSION Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
  D3D12_RESOURCE_DESC Desc{};
  Desc.Dimension = Dimension;
  Desc.Width = Width;
  Desc.Height = Height;
  Desc.DepthOrArraySize = DepthOrArray;
  Desc.MipLevels = Mips;
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  return Desc;
}

// One recorded command list: render targets, an RTV heap and readbacks.
class Frame {
public:
  explicit Frame(Context &Ctx) : Ctx(Ctx) {}

  HRESULT begin() {
    ID3D12Device *Device = Ctx.Device;
    HRESULT Result =
        check("CreateCommandAllocator",
              Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 64};
    if (SUCCEEDED(Result))
      Result =
          check("Create RTV heap",
                Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
    if (FAILED(Result))
      return Result;
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    return S_OK;
  }

  HRESULT texture(const D3D12_RESOURCE_DESC &Desc, ComPtr<ID3D12Resource> &Out,
                  bool Quiet = false) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    HRESULT Result = Ctx.Device->CreateCommittedResource(
        &Default, D3D12_HEAP_FLAG_NONE, &Desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&Out));
    if (!Quiet)
      check("Create render target", Result);
    return Result;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE rtv(ID3D12Resource *Resource,
                                  const D3D12_RENDER_TARGET_VIEW_DESC *Desc) {
    D3D12_CPU_DESCRIPTOR_HANDLE Handle =
        RTVs->GetCPUDescriptorHandleForHeapStart();
    Handle.ptr += NextRTV++ * Ctx.Device->GetDescriptorHandleIncrementSize(
                                  D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    Ctx.Device->CreateRenderTargetView(Resource, Desc, Handle);
    return Handle;
  }

  // A null descriptor for an unbound slot.
  D3D12_CPU_DESCRIPTOR_HANDLE nullRTV() {
    D3D12_RENDER_TARGET_VIEW_DESC Desc{};
    Desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    Desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    return rtv(nullptr, &Desc);
  }

  void clear(D3D12_CPU_DESCRIPTOR_HANDLE Handle, const float (&Color)[4],
             const D3D12_RECT *Rect = nullptr) {
    List->ClearRenderTargetView(Handle, Color, Rect ? 1 : 0, Rect);
  }

  void bind(std::initializer_list<D3D12_CPU_DESCRIPTOR_HANDLE> Handles) {
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> Copy(Handles);
    List->OMSetRenderTargets(UINT(Copy.size()), Copy.data(), FALSE, nullptr);
  }

  void bind(const std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> &Handles) {
    List->OMSetRenderTargets(UINT(Handles.size()), Handles.data(), FALSE,
                             nullptr);
  }

  // Sets a W x H viewport and a scissor of [X0, X1) x [Y0, Y1).
  void area(UINT W, UINT H, LONG X0, LONG Y0, LONG X1, LONG Y1) {
    D3D12_VIEWPORT Viewport{0, 0, float(W), float(H), 0, 1};
    D3D12_RECT Scissor{X0, Y0, X1, Y1};
    List->RSSetViewports(1, &Viewport);
    List->RSSetScissorRects(1, &Scissor);
  }

  void values(std::initializer_list<Value> Values) {
    std::array<std::uint32_t, 32> Words{};
    unsigned I = 0;
    for (const auto &V : Values) {
      std::memcpy(&Words[I], V.Bits.data(), 16);
      I += 4;
    }
    List->SetGraphicsRoot32BitConstants(0, 32, Words.data(), 0);
  }

  void draw(ID3D12PipelineState *Pipeline) {
    List->SetPipelineState(Pipeline);
    List->DrawInstanced(3, 1, 0, 0);
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition = {Resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          Before, After};
    List->ResourceBarrier(1, &Barrier);
  }

  // Records a copy of one subresource of a texture in COPY_SOURCE state.
  HRESULT read(ID3D12Resource *Resource, UINT Subresource, Plane &Out) {
    D3D12_RESOURCE_DESC Desc = Resource->GetDesc();
    Readback Entry;
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, Subresource, 1, 0,
                                      &Entry.Footprint, &Entry.Rows,
                                      &Entry.RowBytes, &Total);
    HRESULT Result =
        check("Create readback",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Total,
                           D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer));
    if (FAILED(Result))
      return Result;
    D3D12_TEXTURE_COPY_LOCATION Dst{Entry.Buffer.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = Entry.Footprint;
    D3D12_TEXTURE_COPY_LOCATION Src{Resource,
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = Subresource;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    Entry.Out = &Out;
    Reads.push_back(std::move(Entry));
    return S_OK;
  }

  // Records a copy of a buffer in COPY_SOURCE state as one row.
  HRESULT readBuffer(ID3D12Resource *Resource, UINT Width, UINT TexelBytes,
                     Plane &Out) {
    Readback Entry;
    UINT64 Bytes = UINT64(Width) * TexelBytes;
    HRESULT Result =
        check("Create readback",
              createBuffer(Ctx.Device, D3D12_HEAP_TYPE_READBACK, Bytes,
                           D3D12_RESOURCE_STATE_COPY_DEST, Entry.Buffer));
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Entry.Buffer.Get(), 0, Resource, 0, Bytes);
    Entry.Footprint.Footprint = {DXGI_FORMAT_UNKNOWN, Width, 1, 1, UINT(Bytes)};
    Entry.Rows = 1;
    Entry.RowBytes = Bytes;
    Entry.Out = &Out;
    Reads.push_back(std::move(Entry));
    return S_OK;
  }

  HRESULT submit() {
    HRESULT Result = check("Close blend list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    Result = waitForQueue(Ctx.Device, Ctx.Queue);
    if (SUCCEEDED(Result))
      Result = check("Device health", Ctx.Device->GetDeviceRemovedReason());
    for (auto &Entry : Reads) {
      if (FAILED(Result))
        break;
      unsigned char *Bytes = nullptr;
      Result = check(
          "Map readback",
          Entry.Buffer->Map(0, nullptr, reinterpret_cast<void **>(&Bytes)));
      if (FAILED(Result))
        break;
      Plane &Out = *Entry.Out;
      const auto &Footprint = Entry.Footprint.Footprint;
      Out.Width = Footprint.Width;
      Out.Height = Entry.Rows;
      Out.Depth = Footprint.Depth;
      Out.RowBytes = Entry.RowBytes;
      Out.Bytes.resize(size_t(Entry.RowBytes * Entry.Rows * Footprint.Depth));
      for (UINT Z = 0; Z < Footprint.Depth; ++Z)
        for (UINT Y = 0; Y < Entry.Rows; ++Y)
          std::memcpy(Out.Bytes.data() + (Z * Entry.Rows + Y) * Entry.RowBytes,
                      Bytes + Entry.Footprint.Offset +
                          (Z * Entry.Rows + Y) * UINT64(Footprint.RowPitch),
                      size_t(Entry.RowBytes));
      D3D12_RANGE Written{0, 0};
      Entry.Buffer->Unmap(0, &Written);
    }
    return Result;
  }

  Context &Ctx;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12DescriptorHeap> RTVs;

private:
  struct Readback {
    ComPtr<ID3D12Resource> Buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT Rows = 0;
    UINT64 RowBytes = 0;
    Plane *Out = nullptr;
  };
  std::vector<Readback> Reads;
  UINT NextRTV = 0;
};

Value floatValue(const std::array<double, 4> &C) {
  return Value::f(float(C[0]), float(C[1]), float(C[2]), float(C[3]));
}

Value clearValue(const float (&C)[4]) {
  return Value::f(C[0], C[1], C[2], C[3]);
}

// Integer targets clear to the float color converted to integers.
Value clearValue(const FormatInfo &F, const float (&C)[4]) {
  if (F.K == Kind::Uint)
    return Value::u(std::uint32_t(C[0]), std::uint32_t(C[1]),
                    std::uint32_t(C[2]), std::uint32_t(C[3]));
  if (F.K == Kind::Sint)
    return Value::i(std::int32_t(C[0]), std::int32_t(C[1]), std::int32_t(C[2]),
                    std::int32_t(C[3]));
  return clearValue(C);
}

//===----------------------------------------------------------------------===//
// Blend: every factor, op, separate alpha, masks, the blend factor,
// dual-source, independent blend, alpha-to-coverage, sample mask, format
// range clamping and sRGB, and pipeline rejections.
//===----------------------------------------------------------------------===//

using Color = std::array<double, 4>;

double factor(D3D12_BLEND B, unsigned C, const Color &S, const Color &S1,
              const Color &D, const Color &F) {
  switch (B) {
  case D3D12_BLEND_ZERO:
    return 0;
  case D3D12_BLEND_ONE:
    return 1;
  case D3D12_BLEND_SRC_COLOR:
    return S[C];
  case D3D12_BLEND_INV_SRC_COLOR:
    return 1 - S[C];
  case D3D12_BLEND_SRC_ALPHA:
    return S[3];
  case D3D12_BLEND_INV_SRC_ALPHA:
    return 1 - S[3];
  case D3D12_BLEND_DEST_ALPHA:
    return D[3];
  case D3D12_BLEND_INV_DEST_ALPHA:
    return 1 - D[3];
  case D3D12_BLEND_DEST_COLOR:
    return D[C];
  case D3D12_BLEND_INV_DEST_COLOR:
    return 1 - D[C];
  case D3D12_BLEND_SRC_ALPHA_SAT:
    return C == 3 ? 1 : std::min(S[3], 1 - D[3]);
  case D3D12_BLEND_BLEND_FACTOR:
    return F[C];
  case D3D12_BLEND_INV_BLEND_FACTOR:
    return 1 - F[C];
  case D3D12_BLEND_SRC1_COLOR:
    return S1[C];
  case D3D12_BLEND_INV_SRC1_COLOR:
    return 1 - S1[C];
  case D3D12_BLEND_SRC1_ALPHA:
    return S1[3];
  case D3D12_BLEND_INV_SRC1_ALPHA:
    return 1 - S1[3];
  case D3D12_BLEND_ALPHA_FACTOR:
    return F[3];
  case D3D12_BLEND_INV_ALPHA_FACTOR:
    return 1 - F[3];
  default:
    return std::nan("");
  }
}

double combine(D3D12_BLEND_OP Op, double S, double FS, double D, double FD) {
  switch (Op) {
  case D3D12_BLEND_OP_ADD:
    return S * FS + D * FD;
  case D3D12_BLEND_OP_SUBTRACT:
    return S * FS - D * FD;
  case D3D12_BLEND_OP_REV_SUBTRACT:
    return D * FD - S * FS;
  case D3D12_BLEND_OP_MIN:
    return std::min(S, D);
  case D3D12_BLEND_OP_MAX:
    return std::max(S, D);
  }
  return std::nan("");
}

// The D3D12 output merger for one target, before format conversion.
Color blendModel(const D3D12_RENDER_TARGET_BLEND_DESC &Desc, const Color &S,
                 const Color &S1, const Color &D, const Color &F) {
  Color Out = S;
  if (Desc.BlendEnable)
    for (unsigned C = 0; C < 4; ++C) {
      bool Alpha = C == 3;
      Out[C] = combine(
          Alpha ? Desc.BlendOpAlpha : Desc.BlendOp, S[C],
          factor(Alpha ? Desc.SrcBlendAlpha : Desc.SrcBlend, C, S, S1, D, F),
          D[C],
          factor(Alpha ? Desc.DestBlendAlpha : Desc.DestBlend, C, S, S1, D, F));
    }
  for (unsigned C = 0; C < 4; ++C)
    if (!(Desc.RenderTargetWriteMask & (1u << C)))
      Out[C] = D[C];
  return Out;
}

struct BlendCase {
  std::string Name;
  D3D12_RENDER_TARGET_BLEND_DESC Desc;
};

const D3D12_BLEND ColorFactors[] = {D3D12_BLEND_ZERO,
                                    D3D12_BLEND_ONE,
                                    D3D12_BLEND_SRC_COLOR,
                                    D3D12_BLEND_INV_SRC_COLOR,
                                    D3D12_BLEND_SRC_ALPHA,
                                    D3D12_BLEND_INV_SRC_ALPHA,
                                    D3D12_BLEND_DEST_ALPHA,
                                    D3D12_BLEND_INV_DEST_ALPHA,
                                    D3D12_BLEND_DEST_COLOR,
                                    D3D12_BLEND_INV_DEST_COLOR,
                                    D3D12_BLEND_SRC_ALPHA_SAT,
                                    D3D12_BLEND_BLEND_FACTOR,
                                    D3D12_BLEND_INV_BLEND_FACTOR,
                                    D3D12_BLEND_SRC1_COLOR,
                                    D3D12_BLEND_INV_SRC1_COLOR,
                                    D3D12_BLEND_SRC1_ALPHA,
                                    D3D12_BLEND_INV_SRC1_ALPHA,
                                    D3D12_BLEND_ALPHA_FACTOR,
                                    D3D12_BLEND_INV_ALPHA_FACTOR};

// Alpha factors may not name a color.
const D3D12_BLEND AlphaFactors[] = {D3D12_BLEND_ZERO,
                                    D3D12_BLEND_ONE,
                                    D3D12_BLEND_SRC_ALPHA,
                                    D3D12_BLEND_INV_SRC_ALPHA,
                                    D3D12_BLEND_DEST_ALPHA,
                                    D3D12_BLEND_INV_DEST_ALPHA,
                                    D3D12_BLEND_SRC_ALPHA_SAT,
                                    D3D12_BLEND_BLEND_FACTOR,
                                    D3D12_BLEND_INV_BLEND_FACTOR,
                                    D3D12_BLEND_SRC1_ALPHA,
                                    D3D12_BLEND_INV_SRC1_ALPHA,
                                    D3D12_BLEND_ALPHA_FACTOR,
                                    D3D12_BLEND_INV_ALPHA_FACTOR};

const D3D12_BLEND_OP Ops[] = {D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT,
                              D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_MIN,
                              D3D12_BLEND_OP_MAX};

bool isAlphaFactor(D3D12_BLEND B) {
  return B == D3D12_BLEND_ALPHA_FACTOR || B == D3D12_BLEND_INV_ALPHA_FACTOR;
}

// The runtime admits the alpha-factor blends only from DDI 0092 drivers.
std::vector<BlendCase> blendCases(bool AlphaFactor) {
  std::vector<BlendCase> Cases;
  for (D3D12_BLEND B : ColorFactors) {
    if (!AlphaFactor && isAlphaFactor(B))
      continue;
    Cases.push_back({"src factor " + std::to_string(B),
                     blending(B, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD)});
    Cases.push_back({"dest factor " + std::to_string(B),
                     blending(D3D12_BLEND_ZERO, B, D3D12_BLEND_OP_ADD)});
  }
  for (D3D12_BLEND B : AlphaFactors) {
    if (!AlphaFactor && isAlphaFactor(B))
      continue;
    Cases.push_back({"src alpha factor " + std::to_string(B),
                     blending(D3D12_BLEND_ONE, D3D12_BLEND_ZERO,
                              D3D12_BLEND_OP_ADD, B, D3D12_BLEND_ZERO)});
    Cases.push_back({"dest alpha factor " + std::to_string(B),
                     blending(D3D12_BLEND_ONE, D3D12_BLEND_ZERO,
                              D3D12_BLEND_OP_ADD, D3D12_BLEND_ZERO, B)});
  }
  // Ops with factors that MIN and MAX must ignore; alpha takes the next op.
  for (unsigned I = 0; I < std::size(Ops); ++I)
    Cases.push_back(
        {"op " + std::to_string(Ops[I]),
         blending(D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_DEST_COLOR, Ops[I],
                  D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA,
                  Ops[(I + 1) % std::size(Ops)])});
  Cases.push_back(
      {"alpha blend", blending(D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA,
                               D3D12_BLEND_OP_ADD)});
  Cases.push_back({"dual source",
                   blending(D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_INV_SRC1_COLOR,
                            D3D12_BLEND_OP_ADD, D3D12_BLEND_SRC1_ALPHA,
                            D3D12_BLEND_INV_SRC1_ALPHA)});
  // OMSetBlendFactor(nullptr) is not exercised: the runtime forwards it and
  // stock WARP dereferences it.
  for (UINT8 Mask :
       {UINT8(D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_ALPHA),
        UINT8(D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE),
        UINT8(0)}) {
    Cases.push_back({"write mask " + std::to_string(Mask), opaque(Mask)});
    auto Blended =
        blending(D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
                 D3D12_BLEND_ONE, D3D12_BLEND_ONE);
    Blended.RenderTargetWriteMask = Mask;
    Cases.push_back({"blended write mask " + std::to_string(Mask), Blended});
  }
  return Cases;
}

// Every case draws one pixel of an R32G32B32A32_FLOAT row cleared to D.
// Dyadic inputs keep every product exact in single precision.
HRESULT blendMatrix(Context &Ctx) {
  const Color S{0.75, 0.5, 0.25, 0.625}, S1{0.125, 0.375, 0.875, 0.25},
      D{0.25, 0.75, 1.0, 0.5}, F{0.5, 0.25, 0.125, 0.75};
  const float DClear[4] = {float(D[0]), float(D[1]), float(D[2]), float(D[3])};
  const float Factor[4] = {float(F[0]), float(F[1]), float(F[2]), float(F[3])};
  D3D12_FEATURE_DATA_D3D12_OPTIONS13 Options{};
  bool AlphaFactor =
      SUCCEEDED(Ctx.Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS13,
                                                &Options, sizeof(Options))) &&
      Options.AlphaBlendFactorSupported;
  auto Cases = blendCases(AlphaFactor);
  UINT Width = UINT(Cases.size());
  Frame Frame(Ctx);
  ComPtr<ID3D12Resource> Target;
  HRESULT Result = Frame.begin();
  if (SUCCEEDED(Result))
    Result = Frame.texture(textureDesc(DXGI_FORMAT_R32G32B32A32_FLOAT, Width),
                           Target);
  if (FAILED(Result))
    return Result;
  auto Handle = Frame.rtv(Target.Get(), nullptr);
  Frame.clear(Handle, DClear);
  Frame.bind({Handle});
  Frame.values({floatValue(S), floatValue(S1)});
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines(Cases.size());
  for (UINT I = 0; I < Width && SUCCEEDED(Result); ++I) {
    PipelineShape Shape;
    Shape.PS = L"DualPS";
    Shape.Blend.RenderTarget[0] = Cases[I].Desc;
    Result = createPipeline(Ctx, Shape, Pipelines[I]);
    if (FAILED(Result)) {
      std::fprintf(stderr, "Blend case %s pipeline\n", Cases[I].Name.c_str());
      break;
    }
    Frame.List->OMSetBlendFactor(Factor);
    Frame.area(Width, 1, I, 0, I + 1, 1);
    Frame.draw(Pipelines[I].Get());
  }
  Plane Got;
  if (SUCCEEDED(Result)) {
    Frame.transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = Frame.read(Target.Get(), 0, Got);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  const auto &Info = formatInfo(DXGI_FORMAT_R32G32B32A32_FLOAT);
  HRESULT Status = S_OK;
  for (UINT I = 0; I < Width; ++I) {
    Color Want = blendModel(Cases[I].Desc, S, S1, D, F);
    Texel W = pack(Info, floatValue(Want));
    const unsigned char *G = Got.at(I, 0, 0, 16);
    if (std::memcmp(G, W.Bytes.data(), 16)) {
      std::fprintf(stderr, "Blend %s: got %s expected %s\n",
                   Cases[I].Name.c_str(), hex(G, 16).c_str(),
                   hex(W.Bytes.data(), 16).c_str());
      Status = E_FAIL;
    }
  }
  return pass("blend matrix of " + std::to_string(Width) +
                  " cases, alpha factor " +
                  (AlphaFactor ? "supported" : "withheld"),
              Status);
}

// Normalized and small-float targets clamp the source and the result to the
// format range; float targets do neither. sRGB targets blend in linear
// space.
struct RangeCase {
  const char *Name;
  D3D12_RENDER_TARGET_BLEND_DESC Desc;
  Color S, D;
};

HRESULT blendFormat(Context &Ctx, DXGI_FORMAT Format) {
  const auto &Info = formatInfo(Format);
  bool Signed = Info.K == Kind::Snorm;
  bool Float = Info.K == Kind::Float;
  bool Unsigned = !Signed && !(Float && Info.Channels[0].Bits == 16);
  double Lo = Signed ? -1 : 0, Hi = Float ? HUGE_VAL : 1;
  if (Float && Unsigned)
    Lo = 0;
  else if (Float)
    Lo = -HUGE_VAL;
  double Big = Signed ? -2 : 2;
  // Sources avoid 0.5, whose scaled form ties against a cleared UNORM code.
  // The first destination alpha is the one-bit alpha tie at 0.5, which
  // rounds to even (0).
  std::vector<RangeCase> Cases = {
      {"add",
       blending(D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
                D3D12_BLEND_ONE, D3D12_BLEND_ONE),
       {0.25, 0.375, 0.125, 0.25},
       {0.25, 0.25, 0.5, 0.5}},
      {"saturate",
       blending(D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
                D3D12_BLEND_ONE, D3D12_BLEND_ONE),
       {0.75, 0.5, 0.875, 0.75},
       {0.75, 0.75, 0.5, 0.5}},
      {"source clamp",
       blending(D3D12_BLEND_ONE, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_OP_SUBTRACT,
                D3D12_BLEND_ONE, D3D12_BLEND_SRC_ALPHA,
                D3D12_BLEND_OP_SUBTRACT),
       {Big, Big, Big, Big},
       {0.75, 0.25, 0.5, 0.75}},
  };
  if (Signed) {
    Cases[0].S = {-0.25, 0.375, -0.125, 0.25};
    Cases[1].S = {-0.75, -0.5, 0.875, 0.75};
    Cases[1].D = {-0.75, -0.75, 0.5, 0.5};
    Cases[2].D = {0.25, 0.75, 0.5, 0.25};
  }
  UINT Width = UINT(Cases.size());
  Frame Frame(Ctx);
  ComPtr<ID3D12Resource> Target;
  HRESULT Result = Frame.begin();
  if (SUCCEEDED(Result))
    Result = Frame.texture(textureDesc(Format, Width), Target);
  if (FAILED(Result))
    return Result;
  auto Handle = Frame.rtv(Target.Get(), nullptr);
  Frame.bind({Handle});
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines(Cases.size());
  for (UINT I = 0; I < Width && SUCCEEDED(Result); ++I) {
    const float Clear[4] = {float(Cases[I].D[0]), float(Cases[I].D[1]),
                            float(Cases[I].D[2]), float(Cases[I].D[3])};
    D3D12_RECT Rect{LONG(I), 0, LONG(I + 1), 1};
    Frame.clear(Handle, Clear, &Rect);
    PipelineShape Shape;
    Shape.Formats = {Format};
    Shape.Blend.RenderTarget[0] = Cases[I].Desc;
    Result = createPipeline(Ctx, Shape, Pipelines[I]);
    Frame.values({floatValue(Cases[I].S)});
    Frame.area(Width, 1, I, 0, I + 1, 1);
    if (SUCCEEDED(Result))
      Frame.draw(Pipelines[I].Get());
  }
  Plane Got;
  if (SUCCEEDED(Result)) {
    Frame.transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = Frame.read(Target.Get(), 0, Got);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  std::string Name = std::string("blend range");
  return pass(Name + " " + Info.Name,
              compare(Name, Info, Got, [&](UINT X, UINT, UINT) {
                const auto &C = Cases[X];
                Color S = C.S;
                for (auto &V : S)
                  V = std::clamp(V, Lo, Hi);
                Color D = unpack(Info, pack(Info, floatValue(C.D)));
                Color Out = blendModel(C.Desc, S, S, D, {1, 1, 1, 1});
                for (auto &V : Out)
                  V = std::clamp(V, Lo, Hi);
                return pack(Info, floatValue(Out));
              }));
}

// Two targets: with independent blending each follows its own state;
// without it both follow target 0's.
HRESULT independentBlend(Context &Ctx) {
  const Color S0{0.25, 0.5, 0.75, 0.125}, S1{0.5, 0.25, 0.125, 0.75},
      D{0.125, 0.25, 0.5, 0.25};
  const float Clear[4] = {float(D[0]), float(D[1]), float(D[2]), float(D[3])};
  auto Add = blending(D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
                      D3D12_BLEND_ONE, D3D12_BLEND_ONE);
  auto Red = opaque(D3D12_COLOR_WRITE_ENABLE_RED);
  Frame Frame(Ctx);
  ComPtr<ID3D12Resource> Targets[2];
  HRESULT Result = Frame.begin();
  for (auto &T : Targets)
    if (SUCCEEDED(Result))
      Result = Frame.texture(textureDesc(DXGI_FORMAT_R32G32B32A32_FLOAT, 2), T);
  if (FAILED(Result))
    return Result;
  auto H0 = Frame.rtv(Targets[0].Get(), nullptr);
  auto H1 = Frame.rtv(Targets[1].Get(), nullptr);
  Frame.clear(H0, Clear);
  Frame.clear(H1, Clear);
  Frame.bind({H0, H1});
  Frame.values({floatValue(S0), floatValue(S1)});
  ComPtr<ID3D12PipelineState> Pipelines[2];
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I) {
    PipelineShape Shape;
    Shape.PS = L"DualPS";
    Shape.Formats = {DXGI_FORMAT_R32G32B32A32_FLOAT,
                     DXGI_FORMAT_R32G32B32A32_FLOAT};
    Shape.Blend.IndependentBlendEnable = I == 0;
    Shape.Blend.RenderTarget[0] = Add;
    Shape.Blend.RenderTarget[1] = Red;
    Result = createPipeline(Ctx, Shape, Pipelines[I]);
    Frame.area(2, 1, I, 0, I + 1, 1);
    if (SUCCEEDED(Result))
      Frame.draw(Pipelines[I].Get());
  }
  Plane Got[2];
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I) {
    Frame.transition(Targets[I].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = Frame.read(Targets[I].Get(), 0, Got[I]);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  const auto &Info = formatInfo(DXGI_FORMAT_R32G32B32A32_FLOAT);
  HRESULT Status = S_OK;
  for (UINT T = 0; T < 2; ++T)
    if (FAILED(compare("independent blend target " + std::to_string(T), Info,
                       Got[T], [&](UINT X, UINT, UINT) {
                         const auto &Desc = T == 0 || X == 1 ? Add : Red;
                         Color S = T ? S1 : S0;
                         return pack(Info, floatValue(blendModel(
                                               Desc, S, S, D, {1, 1, 1, 1})));
                       })))
      Status = E_FAIL;
  return pass("independent blend", Status);
}

// At one sample, alpha-to-coverage keeps a pixel at alpha one and drops it
// at alpha zero, and the sample mask's bit 0 gates the write.
HRESULT coverage(Context &Ctx) {
  struct Case {
    const char *Name;
    bool AlphaToCoverage;
    UINT SampleMask;
    float Alpha;
    bool Written;
  } Cases[] = {
      {"alpha-to-coverage alpha 1", true, UINT_MAX, 1.0f, true},
      {"alpha-to-coverage alpha 0", true, UINT_MAX, 0.0f, false},
      {"sample mask 0", false, 0, 1.0f, false},
      {"sample mask 1", false, 1, 1.0f, true},
      {"sample mask ~1", false, ~1u, 1.0f, false},
  };
  const float Clear[4] = {0.25f, 0.5f, 0.75f, 0.5f};
  UINT Width = UINT(std::size(Cases));
  Frame Frame(Ctx);
  ComPtr<ID3D12Resource> Target;
  HRESULT Result = Frame.begin();
  if (SUCCEEDED(Result))
    Result = Frame.texture(textureDesc(DXGI_FORMAT_R32G32B32A32_FLOAT, Width),
                           Target);
  if (FAILED(Result))
    return Result;
  auto Handle = Frame.rtv(Target.Get(), nullptr);
  Frame.clear(Handle, Clear);
  Frame.bind({Handle});
  ComPtr<ID3D12PipelineState> Pipelines[std::size(Cases)];
  for (UINT I = 0; I < Width && SUCCEEDED(Result); ++I) {
    PipelineShape Shape;
    Shape.Blend.AlphaToCoverageEnable = Cases[I].AlphaToCoverage;
    Shape.SampleMask = Cases[I].SampleMask;
    Result = createPipeline(Ctx, Shape, Pipelines[I]);
    Frame.values({Value::f(1.0f, 0.0f, 0.125f, Cases[I].Alpha)});
    Frame.area(Width, 1, I, 0, I + 1, 1);
    if (SUCCEEDED(Result))
      Frame.draw(Pipelines[I].Get());
  }
  Plane Got;
  if (SUCCEEDED(Result)) {
    Frame.transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = Frame.read(Target.Get(), 0, Got);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  const auto &Info = formatInfo(DXGI_FORMAT_R32G32B32A32_FLOAT);
  return pass(
      "coverage", compare("coverage", Info, Got, [&](UINT X, UINT, UINT) {
        return pack(Info, Cases[X].Written
                              ? Value::f(1.0f, 0.0f, 0.125f, Cases[X].Alpha)
                              : clearValue(Clear));
      }));
}

// Pipeline states the runtime or driver must refuse.
HRESULT rejections(Context &Ctx) {
  struct Case {
    const char *Name;
    const wchar_t *PS;
    std::vector<DXGI_FORMAT> Formats;
    D3D12_RENDER_TARGET_BLEND_DESC Desc[2];
    bool Independent;
  };
  auto Add = blending(D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD);
  auto Both = Add;
  Both.LogicOpEnable = TRUE;
  Both.LogicOp = D3D12_LOGIC_OP_XOR;
  auto Dual =
      blending(D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD);
  Case Cases[] = {
      {"blend on an integer target",
       L"UintPS",
       {DXGI_FORMAT_R32_UINT},
       {Add, opaque()},
       false},
      {"logic op on a float target",
       L"FloatPS",
       {DXGI_FORMAT_R32G32B32A32_FLOAT},
       {logic(D3D12_LOGIC_OP_XOR), opaque()},
       false},
      {"logic op on a signed target",
       L"IntPS",
       {DXGI_FORMAT_R32_SINT},
       {logic(D3D12_LOGIC_OP_XOR), opaque()},
       false},
      {"blend with a logic op",
       L"UintPS",
       {DXGI_FORMAT_R32_UINT},
       {Both, opaque()},
       false},
      {"dual source with two targets",
       L"DualPS",
       {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT},
       {Dual, opaque()},
       false},
  };
  HRESULT Status = S_OK;
  for (const auto &C : Cases) {
    PipelineShape Shape;
    Shape.PS = C.PS;
    Shape.Formats = C.Formats;
    Shape.Blend.IndependentBlendEnable = C.Independent;
    Shape.Blend.RenderTarget[0] = C.Desc[0];
    Shape.Blend.RenderTarget[1] = C.Desc[1];
    ComPtr<ID3D12PipelineState> Pipeline;
    HRESULT Result = createPipeline(Ctx, Shape, Pipeline, true);
    if (SUCCEEDED(Result) || Pipeline) {
      std::fprintf(stderr, "Pipeline with %s was accepted\n", C.Name);
      Status = E_FAIL;
    }
  }
  return pass("blend rejections", Status);
}

HRESULT exerciseBlend(Context &Ctx) {
  HRESULT Status = S_OK;
  auto Run = [&](HRESULT Result) {
    if (FAILED(Result))
      Status = E_FAIL;
  };
  Run(blendMatrix(Ctx));
  for (DXGI_FORMAT Format :
       {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_SNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
        DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_SNORM,
        DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_B5G6R5_UNORM,
        DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM,
        DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_R32_FLOAT})
    Run(blendFormat(Ctx, Format));
  Run(independentBlend(Ctx));
  Run(coverage(Ctx));
  Run(rejections(Ctx));
  return Status;
}

//===----------------------------------------------------------------------===//
// Logic ops: all sixteen on every unsigned target, eight targets at a time.
//===----------------------------------------------------------------------===//

std::uint32_t logicModel(D3D12_LOGIC_OP Op, std::uint32_t S, std::uint32_t D) {
  switch (Op) {
  case D3D12_LOGIC_OP_CLEAR:
    return 0;
  case D3D12_LOGIC_OP_SET:
    return ~0u;
  case D3D12_LOGIC_OP_COPY:
    return S;
  case D3D12_LOGIC_OP_COPY_INVERTED:
    return ~S;
  case D3D12_LOGIC_OP_NOOP:
    return D;
  case D3D12_LOGIC_OP_INVERT:
    return ~D;
  case D3D12_LOGIC_OP_AND:
    return S & D;
  case D3D12_LOGIC_OP_NAND:
    return ~(S & D);
  case D3D12_LOGIC_OP_OR:
    return S | D;
  case D3D12_LOGIC_OP_NOR:
    return ~(S | D);
  case D3D12_LOGIC_OP_XOR:
    return S ^ D;
  case D3D12_LOGIC_OP_EQUIV:
    return ~(S ^ D);
  case D3D12_LOGIC_OP_AND_REVERSE:
    return S & ~D;
  case D3D12_LOGIC_OP_AND_INVERTED:
    return ~S & D;
  case D3D12_LOGIC_OP_OR_REVERSE:
    return S | ~D;
  case D3D12_LOGIC_OP_OR_INVERTED:
    return ~S | D;
  }
  return 0;
}

// Source and destination values within every channel's range: stock masks
// out-of-range logic-op sources where FeMe clamps them.
Value inRange(const FormatInfo &F, const Value &V) {
  Value Out{};
  for (const auto &C : F.Channels)
    Out.Bits[C.Source] =
        V.Bits[C.Source] & std::uint32_t((std::uint64_t(1) << C.Bits) - 1);
  return Out;
}

HRESULT logicGroup(Context &Ctx, const std::vector<DXGI_FORMAT> &Formats,
                   bool Masked) {
  constexpr UINT Width = 16;
  const Value S = Value::u(0xa5c3f00fu, 0x5a3c0ff0u, 0xf0f0a5a5u, 0x0ff05ac3u);
  const Value D = Value::u(0x3c3cc3c3u, 0x96969696u, 0x0f0ff0f0u, 0x6666aaaau);
  Frame Frame(Ctx);
  HRESULT Result = Frame.begin();
  std::vector<ComPtr<ID3D12Resource>> Targets(Formats.size());
  std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> Handles;
  std::vector<Value> Sources, Dests;
  for (size_t I = 0; I < Formats.size() && SUCCEEDED(Result); ++I) {
    Result = Frame.texture(textureDesc(Formats[I], Width), Targets[I]);
    if (SUCCEEDED(Result))
      Handles.push_back(Frame.rtv(Targets[I].Get(), nullptr));
    const auto &Info = formatInfo(Formats[I]);
    Sources.push_back(inRange(Info, S));
    Dests.push_back(inRange(Info, D));
  }
  if (FAILED(Result))
    return Result;
  Frame.bind(Handles);
  auto Set = [&](const std::vector<Value> &Values) {
    std::array<std::uint32_t, 32> Words{};
    for (size_t I = 0; I < Values.size(); ++I)
      std::memcpy(&Words[I * 4], Values[I].Bits.data(), 16);
    Frame.List->SetGraphicsRoot32BitConstants(0, 32, Words.data(), 0);
  };
  PipelineShape Plain;
  Plain.PS = L"UintMRTPS";
  Plain.Formats = Formats;
  ComPtr<ID3D12PipelineState> Copy;
  Result = createPipeline(Ctx, Plain, Copy);
  std::vector<ComPtr<ID3D12PipelineState>> Pipelines(Width);
  for (UINT Op = 0; Op < Width && SUCCEEDED(Result); ++Op) {
    PipelineShape Shape = Plain;
    Shape.Blend.RenderTarget[0] = logic(D3D12_LOGIC_OP(Op));
    if (Masked)
      Shape.Blend.RenderTarget[0].RenderTargetWriteMask =
          D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_BLUE;
    Result = createPipeline(Ctx, Shape, Pipelines[Op]);
    if (FAILED(Result))
      break;
    Frame.area(Width, 1, Op, 0, Op + 1, 1);
    Set(Dests);
    Frame.draw(Copy.Get());
    Set(Sources);
    Frame.draw(Pipelines[Op].Get());
  }
  std::vector<Plane> Got(Formats.size());
  for (size_t I = 0; I < Formats.size() && SUCCEEDED(Result); ++I) {
    Frame.transition(Targets[I].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = Frame.read(Targets[I].Get(), 0, Got[I]);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = S_OK;
  for (size_t I = 0; I < Formats.size(); ++I) {
    const auto &Info = formatInfo(Formats[I]);
    std::string Name = Masked ? "masked logic op" : "logic op";
    if (FAILED(compare(Name, Info, Got[I], [&](UINT X, UINT, UINT) {
          Value Out = Dests[I];
          for (unsigned C = 0; C < 4; ++C)
            if (!Masked || C == 0 || C == 2)
              Out.Bits[C] = logicModel(D3D12_LOGIC_OP(X), Sources[I].Bits[C],
                                       Dests[I].Bits[C]);
          return pack(Info, inRange(Info, Out));
        })))
      Status = E_FAIL;
    else
      pass(Name + " " + Info.Name, S_OK);
  }
  return Status;
}

HRESULT exerciseLogicOp(Context &Ctx) {
  const std::vector<DXGI_FORMAT> First = {
      DXGI_FORMAT_R8_UINT,       DXGI_FORMAT_R8G8_UINT,
      DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R16_UINT,
      DXGI_FORMAT_R16G16_UINT,   DXGI_FORMAT_R16G16B16A16_UINT,
      DXGI_FORMAT_R32_UINT,      DXGI_FORMAT_R32G32B32A32_UINT};
  const std::vector<DXGI_FORMAT> Second = {DXGI_FORMAT_R32G32_UINT,
                                           DXGI_FORMAT_R32G32B32_UINT,
                                           DXGI_FORMAT_R10G10B10A2_UINT};
  HRESULT Status = S_OK;
  D3D12_FEATURE_DATA_D3D12_OPTIONS Options{};
  if (FAILED(check("Query logic-op support", Ctx.Device->CheckFeatureSupport(
                                                 D3D12_FEATURE_D3D12_OPTIONS,
                                                 &Options, sizeof(Options)))) ||
      !Options.OutputMergerLogicOp) {
    std::fprintf(stderr, "OutputMergerLogicOp is not reported\n");
    Status = E_FAIL;
  }
  for (const auto *Group : {&First, &Second})
    for (bool Masked : {false, true})
      if (FAILED(logicGroup(Ctx, *Group, Masked)))
        Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Multiple render targets and subresource views.
//===----------------------------------------------------------------------===//

// Eight targets of mixed formats, cleared and then drawn in their left half.
HRESULT mixedTargets(Context &Ctx) {
  constexpr UINT W = 4, H = 2;
  const DXGI_FORMAT Formats[8] = {
      DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
      DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT,
      DXGI_FORMAT_R16G16_UNORM,       DXGI_FORMAT_B8G8R8A8_UNORM,
      DXGI_FORMAT_R32_UINT,           DXGI_FORMAT_R8G8B8A8_SINT};
  const Value Draw[8] = {Value::f(1.5f, -2.0f, 0.25f, 8.0f),
                         Value::f(0.25f, 0.75f, 0.125f, 1.0f),
                         Value::f(0.5f, -3.25f, 0.1f, 2.0f),
                         Value::f(42.5f, 0, 0, 0),
                         Value::f(0.25f, 0.75f, 0, 0),
                         Value::f(0.25f, 0.75f, 0.125f, 0.625f),
                         Value::u(0xdeadbeefu, 0, 0, 0),
                         Value::i(-5, 100, -128, 127)};
  const float Clears[8][4] = {{0.5f, 0.5f, 0.5f, 0.5f},
                              {0, 0, 0, 0},
                              {1, 2, 3, 4},
                              {-1, 0, 0, 0},
                              {1, 0, 0, 0},
                              {0, 0, 1, 1},
                              {7, 0, 0, 0},
                              {-1, 2, -3, 4}};
  Frame Frame(Ctx);
  HRESULT Result = Frame.begin();
  ComPtr<ID3D12Resource> Targets[8];
  std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> Handles;
  for (UINT I = 0; I < 8 && SUCCEEDED(Result); ++I) {
    Result = Frame.texture(textureDesc(Formats[I], W, H), Targets[I]);
    if (SUCCEEDED(Result)) {
      Handles.push_back(Frame.rtv(Targets[I].Get(), nullptr));
      Frame.clear(Handles.back(), Clears[I]);
    }
  }
  PipelineShape Shape;
  Shape.PS = L"MixedPS";
  Shape.Formats.assign(std::begin(Formats), std::end(Formats));
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Shape, Pipeline);
  if (FAILED(Result))
    return Result;
  Frame.bind(Handles);
  Frame.values(
      {Draw[0], Draw[1], Draw[2], Draw[3], Draw[4], Draw[5], Draw[6], Draw[7]});
  Frame.area(W, H, 0, 0, W / 2, H);
  Frame.draw(Pipeline.Get());
  Plane Got[8];
  for (UINT I = 0; I < 8 && SUCCEEDED(Result); ++I) {
    Frame.transition(Targets[I].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = Frame.read(Targets[I].Get(), 0, Got[I]);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = S_OK;
  for (UINT I = 0; I < 8; ++I) {
    const auto &Info = formatInfo(Formats[I]);
    if (FAILED(compare("eight targets slot " + std::to_string(I), Info, Got[I],
                       [&](UINT X, UINT, UINT) {
                         return pack(Info, X < W / 2
                                               ? Draw[I]
                                               : clearValue(Info, Clears[I]));
                       })))
      Status = E_FAIL;
  }
  return pass("eight mixed targets", Status);
}

// Unbound slots: null descriptors and UNKNOWN pipeline formats leave the
// other targets at their output locations.
HRESULT nullSlots(Context &Ctx) {
  constexpr UINT W = 2;
  const float Clear[4] = {0.5f, 0.25f, 0.125f, 1.0f};
  std::array<Value, 8> Draw;
  for (UINT I = 0; I < 8; ++I)
    Draw[I] = Value::f(float(I), float(I) + 0.5f, -float(I), 0.25f * I);
  Frame Frame(Ctx);
  HRESULT Result = Frame.begin();
  ComPtr<ID3D12Resource> Targets[3];
  D3D12_CPU_DESCRIPTOR_HANDLE Handles[3];
  for (UINT I = 0; I < 3 && SUCCEEDED(Result); ++I) {
    Result = Frame.texture(textureDesc(DXGI_FORMAT_R32G32B32A32_FLOAT, W),
                           Targets[I]);
    if (SUCCEEDED(Result)) {
      Handles[I] = Frame.rtv(Targets[I].Get(), nullptr);
      Frame.clear(Handles[I], Clear);
    }
  }
  constexpr DXGI_FORMAT F = DXGI_FORMAT_R32G32B32A32_FLOAT,
                        U = DXGI_FORMAT_UNKNOWN;
  // Slots 0 and 2 render; slot 1 has no format and slot 3 a null view.
  PipelineShape Gaps;
  Gaps.PS = L"FloatMRTPS";
  Gaps.Formats = {F, U, F, F};
  // Only slot 7 renders.
  PipelineShape Last;
  Last.PS = L"FloatMRTPS";
  Last.Formats = {U, U, U, U, U, U, U, F};
  ComPtr<ID3D12PipelineState> GapPipeline, LastPipeline;
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Gaps, GapPipeline);
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Last, LastPipeline);
  if (FAILED(Result))
    return Result;
  Frame.values(
      {Draw[0], Draw[1], Draw[2], Draw[3], Draw[4], Draw[5], Draw[6], Draw[7]});
  auto Null = Frame.nullRTV();
  Frame.area(W, 1, 0, 0, 1, 1);
  Frame.bind({Handles[0], Null, Handles[1], Null});
  Frame.draw(GapPipeline.Get());
  Frame.bind({Null, Null, Null, Null, Null, Null, Null, Handles[2]});
  Frame.draw(LastPipeline.Get());
  Plane Got[3];
  for (UINT I = 0; I < 3 && SUCCEEDED(Result); ++I) {
    Frame.transition(Targets[I].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    Result = Frame.read(Targets[I].Get(), 0, Got[I]);
  }
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  const auto &Info = formatInfo(F);
  const UINT Slot[3] = {0, 2, 7};
  HRESULT Status = S_OK;
  for (UINT I = 0; I < 3; ++I)
    if (FAILED(compare("null slots target " + std::to_string(I), Info, Got[I],
                       [&](UINT X, UINT, UINT) {
                         return pack(Info, X == 0 ? Draw[Slot[I]]
                                                  : clearValue(Clear));
                       })))
      Status = E_FAIL;
  return pass("null render-target slots", Status);
}

Value subresourceValue(UINT Index) {
  return Value::f(float(Index), 0.5f, -float(Index), 1.0f);
}

// RTVs of 2D-array slices and mips, 3D W slices, 1D textures and arrays:
// clears cover every slice in the view, draws its first slice.
HRESULT subresourceTargets(Context &Ctx) {
  constexpr DXGI_FORMAT F = DXGI_FORMAT_R32G32B32A32_FLOAT;
  const auto &Info = formatInfo(F);
  const float Cleared[4] = {9, 9, 9, 9};
  const Value Drawn = Value::f(0.25f, 0.75f, 1.5f, -2.0f);
  Frame Frame(Ctx);
  HRESULT Result = Frame.begin();
  ComPtr<ID3D12Resource> Array, Volume, Line, Lines;
  if (SUCCEEDED(Result))
    Result = Frame.texture(textureDesc(F, 8, 8, 3, 2), Array);
  if (SUCCEEDED(Result))
    Result = Frame.texture(
        textureDesc(F, 8, 8, 4, 2, D3D12_RESOURCE_DIMENSION_TEXTURE3D), Volume);
  if (SUCCEEDED(Result))
    Result = Frame.texture(
        textureDesc(F, 16, 1, 1, 2, D3D12_RESOURCE_DIMENSION_TEXTURE1D), Line);
  if (SUCCEEDED(Result))
    Result = Frame.texture(
        textureDesc(F, 8, 1, 3, 1, D3D12_RESOURCE_DIMENSION_TEXTURE1D), Lines);
  PipelineShape Shape;
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Shape, Pipeline);
  if (FAILED(Result))
    return Result;
  Frame.values({Drawn});
  // Give every subresource or W slice its own starting value.
  auto ClearTo = [&](D3D12_CPU_DESCRIPTOR_HANDLE Handle, const Value &V) {
    const float Color[4] = {V[0], V[1], V[2], V[3]};
    Frame.clear(Handle, Color);
  };
  auto DrawTo = [&](D3D12_CPU_DESCRIPTOR_HANDLE Handle, UINT W, UINT H) {
    Frame.bind({Handle});
    Frame.area(W, H, 0, 0, W, H);
    Frame.draw(Pipeline.Get());
  };
  D3D12_RENDER_TARGET_VIEW_DESC View{F};
  View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
  for (UINT Mip = 0; Mip < 2; ++Mip)
    for (UINT Slice = 0; Slice < 3; ++Slice) {
      View.Texture2DArray = {Mip, Slice, 1, 0};
      ClearTo(Frame.rtv(Array.Get(), &View), subresourceValue(Mip + Slice * 2));
    }
  // Mip 0 slices 1-2 clear; the draw lands on mip 1 slice 2 only.
  View.Texture2DArray = {0, 1, 2, 0};
  Frame.clear(Frame.rtv(Array.Get(), &View), Cleared);
  View.Texture2DArray = {1, 2, UINT(-1), 0};
  DrawTo(Frame.rtv(Array.Get(), &View), 4, 4);
  View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
  for (UINT W = 0; W < 4; ++W) {
    View.Texture3D = {0, W, 1};
    ClearTo(Frame.rtv(Volume.Get(), &View), subresourceValue(W));
  }
  View.Texture3D = {1, 0, UINT(-1)};
  ClearTo(Frame.rtv(Volume.Get(), &View), subresourceValue(10));
  // W slices 1-2 of mip 0 clear; draws land on mip 0 slice 3 and mip 1
  // slice 1.
  View.Texture3D = {0, 1, 2};
  Frame.clear(Frame.rtv(Volume.Get(), &View), Cleared);
  View.Texture3D = {0, 3, 1};
  DrawTo(Frame.rtv(Volume.Get(), &View), 8, 8);
  View.Texture3D = {1, 1, 1};
  DrawTo(Frame.rtv(Volume.Get(), &View), 4, 4);
  View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
  for (UINT Mip = 0; Mip < 2; ++Mip) {
    View.Texture1D = {Mip};
    ClearTo(Frame.rtv(Line.Get(), &View), subresourceValue(Mip));
  }
  View.Texture1D = {1};
  DrawTo(Frame.rtv(Line.Get(), &View), 8, 1);
  View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
  View.Texture1DArray = {0, 0, 3};
  ClearTo(Frame.rtv(Lines.Get(), &View), subresourceValue(5));
  View.Texture1DArray = {0, 1, 1};
  DrawTo(Frame.rtv(Lines.Get(), &View), 8, 1);
  Plane ArrayGot[6], VolumeGot[2], LineGot[2], LinesGot[3];
  for (auto *Resource : {Array.Get(), Volume.Get(), Line.Get(), Lines.Get()})
    Frame.transition(Resource, D3D12_RESOURCE_STATE_RENDER_TARGET,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (UINT I = 0; I < 6 && SUCCEEDED(Result); ++I)
    Result = Frame.read(Array.Get(), I, ArrayGot[I]);
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I)
    Result = Frame.read(Volume.Get(), I, VolumeGot[I]);
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I)
    Result = Frame.read(Line.Get(), I, LineGot[I]);
  for (UINT I = 0; I < 3 && SUCCEEDED(Result); ++I)
    Result = Frame.read(Lines.Get(), I, LinesGot[I]);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status = S_OK;
  auto Check = [&](const std::string &Name, const Plane &Got, auto Want) {
    if (FAILED(compare(Name, Info, Got, Want)))
      Status = E_FAIL;
  };
  for (UINT Mip = 0; Mip < 2; ++Mip)
    for (UINT Slice = 0; Slice < 3; ++Slice)
      Check("2D array mip " + std::to_string(Mip) + " slice " +
                std::to_string(Slice),
            ArrayGot[Mip + Slice * 2], [&](UINT, UINT, UINT) {
              if (Mip == 0 && Slice > 0)
                return pack(Info, clearValue(Cleared));
              if (Mip == 1 && Slice == 2)
                return pack(Info, Drawn);
              return pack(Info, subresourceValue(Mip + Slice * 2));
            });
  Check("3D mip 0", VolumeGot[0], [&](UINT, UINT, UINT Z) {
    if (Z == 1 || Z == 2)
      return pack(Info, clearValue(Cleared));
    return pack(Info, Z == 3 ? Drawn : subresourceValue(Z));
  });
  Check("3D mip 1", VolumeGot[1], [&](UINT, UINT, UINT Z) {
    return pack(Info, Z == 1 ? Drawn : subresourceValue(10));
  });
  Check("1D mip 0", LineGot[0],
        [&](UINT, UINT, UINT) { return pack(Info, subresourceValue(0)); });
  Check("1D mip 1", LineGot[1],
        [&](UINT, UINT, UINT) { return pack(Info, Drawn); });
  for (UINT Slice = 0; Slice < 3; ++Slice)
    Check("1D array slice " + std::to_string(Slice), LinesGot[Slice],
          [&](UINT, UINT, UINT) {
            return pack(Info, Slice == 1 ? Drawn : subresourceValue(5));
          });
  return pass("subresource render targets", Status);
}

// Buffer render-target views: element ranges of a render-target buffer
// clear and draw as a one-row target.
HRESULT bufferTargets(Context &Ctx) {
  constexpr DXGI_FORMAT F = DXGI_FORMAT_R32G32B32A32_FLOAT;
  const auto &Info = formatInfo(F);
  const float Cleared[4] = {9, 9, 9, 9};
  const Value Drawn = Value::f(0.25f, 0.75f, 1.5f, -2.0f);
  Frame Frame(Ctx);
  HRESULT Result = Frame.begin();
  ComPtr<ID3D12Resource> Buffer;
  if (SUCCEEDED(Result))
    Result = check("Create render-target buffer",
                   createBuffer(Ctx.Device, D3D12_HEAP_TYPE_DEFAULT, 16 * 16,
                                D3D12_RESOURCE_STATE_COMMON, Buffer,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET));
  PipelineShape Shape;
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Shape, Pipeline);
  if (FAILED(Result))
    return Result;
  Frame.values({Drawn});
  Frame.transition(Buffer.Get(), D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
  D3D12_RENDER_TARGET_VIEW_DESC View{F};
  View.ViewDimension = D3D12_RTV_DIMENSION_BUFFER;
  View.Buffer = {0, 16};
  const Value Base = subresourceValue(1);
  const float BaseColor[4] = {Base[0], Base[1], Base[2], Base[3]};
  Frame.clear(Frame.rtv(Buffer.Get(), &View), BaseColor);
  // Elements 12-13 clear; the draw covers view columns 2-5 of elements 4-11.
  View.Buffer = {12, 2};
  Frame.clear(Frame.rtv(Buffer.Get(), &View), Cleared);
  View.Buffer = {4, 8};
  Frame.bind({Frame.rtv(Buffer.Get(), &View)});
  Frame.area(8, 1, 2, 0, 6, 1);
  Frame.draw(Pipeline.Get());
  Frame.transition(Buffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Plane Got;
  Result = Frame.readBuffer(Buffer.Get(), 16, Info.Bytes, Got);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  HRESULT Status =
      compare("buffer elements", Info, Got, [&](UINT X, UINT, UINT) {
        if (X >= 6 && X < 10)
          return pack(Info, Drawn);
        if (X == 12 || X == 13)
          return pack(Info, clearValue(Cleared));
        return pack(Info, Base);
      });
  return pass("buffer render targets", Status);
}
HRESULT exerciseMRT(Context &Ctx) {
  HRESULT Status = S_OK;
  for (auto *Case :
       {mixedTargets, nullSlots, subresourceTargets, bufferTargets})
    if (FAILED(Case(Ctx)))
      Status = E_FAIL;
  return Status;
}

//===----------------------------------------------------------------------===//
// Render-target formats: clear and draw conversion for every format.
//===----------------------------------------------------------------------===//

struct FormatValues {
  float Clear[4];
  Value Draw;
  const wchar_t *PS;
};

// Values whose conversions avoid rounding ties, with out-of-range
// components for the clamps.
FormatValues formatValues(const FormatInfo &F) {
  switch (F.K) {
  case Kind::Unorm:
    return {{0.25f, 0.75f, 0.125f, 1.0f},
            Value::f(1.5f, -0.5f, 0.625f, 0.375f),
            L"FloatPS"};
  case Kind::Snorm:
    return {{-0.25f, 0.75f, 0.125f, -1.0f},
            Value::f(2.0f, -1.5f, -0.625f, 0.375f),
            L"FloatPS"};
  case Kind::Srgb:
    return {{0.25f, 0.5f, 0.125f, 0.25f},
            Value::f(1.0f, 0.0f, 0.75f, 0.625f),
            L"FloatPS"};
  case Kind::Uint:
    return {{7, 200, 3, 1}, Value::u(300, 5, 70000, 0xffffffffu), L"UintPS"};
  case Kind::Sint:
    return {{-7, 100, 3, -1}, Value::i(-200, 200, -40000, 40000), L"IntPS"};
  case Kind::SharedExp:
    return {
        {0.5f, 0.25f, 1.0f, 0}, Value::f(3.0f, 0.75f, 0.125f, 0), L"FloatPS"};
  case Kind::Float:
    break;
  }
  if (F.Channels[0].Bits == 32)
    return {{0.1f, -2.5f, 1e30f, -0.5f},
            Value::f(3.25f, 0.333f, -7.0f, 65536.0f),
            L"FloatPS"};
  if (F.Channels[0].Bits == 16)
    return {{0.1f, -2.5f, 0.333333f, 1.0f},
            Value::f(65504.0f, -6.1035156e-05f, 0.2f, -3.75f),
            L"FloatPS"};
  return {
      {0.25f, 1.5f, 3.0f, 0}, Value::f(0.11f, -1.0f, 100.0f, 0), L"FloatPS"};
}

bool reportsRenderTarget(ID3D12Device *Device, DXGI_FORMAT Format) {
  D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{Format};
  return SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                               &Support, sizeof(Support))) &&
         (Support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET);
}

HRESULT formatCase(Context &Ctx, const FormatInfo &F, bool &Skipped) {
  constexpr UINT W = 4, H = 2;
  Skipped = false;
  if (!reportsRenderTarget(Ctx.Device, F.Format)) {
    // The runtime withholds these from the owned driver (see the
    // format-support probe).
    if (F.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
        F.Format == DXGI_FORMAT_A4B4G4R4_UNORM) {
      Skipped = true;
      return S_OK;
    }
    std::fprintf(stderr, "%s reports no render-target support\n", F.Name);
    return E_FAIL;
  }
  FormatValues V = formatValues(F);
  Frame Frame(Ctx);
  ComPtr<ID3D12Resource> Target;
  HRESULT Result = Frame.begin();
  if (SUCCEEDED(Result))
    Result = Frame.texture(textureDesc(F.Format, W, H), Target);
  PipelineShape Shape;
  Shape.PS = V.PS;
  Shape.Formats = {F.Format};
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = createPipeline(Ctx, Shape, Pipeline);
  if (FAILED(Result))
    return Result;
  auto Handle = Frame.rtv(Target.Get(), nullptr);
  Frame.clear(Handle, V.Clear);
  // A rectangle clear of the bottom-right texel to the draw's clear form.
  const float Second[4] = {V.Clear[3], V.Clear[2], V.Clear[1], V.Clear[0]};
  D3D12_RECT Corner{W - 1, H - 1, W, H};
  Frame.clear(Handle, Second, &Corner);
  Frame.bind({Handle});
  Frame.values({V.Draw});
  Frame.area(W, H, 0, 0, W / 2, H);
  Frame.draw(Pipeline.Get());
  Plane Got;
  Frame.transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
  Result = Frame.read(Target.Get(), 0, Got);
  if (SUCCEEDED(Result))
    Result = Frame.submit();
  if (FAILED(Result))
    return Result;
  return compare("render-target format", F, Got, [&](UINT X, UINT Y, UINT) {
    if (X < W / 2)
      return pack(F, V.Draw);
    if (X == W - 1 && Y == H - 1)
      return pack(F, clearValue(F, Second));
    return pack(F, clearValue(F, V.Clear));
  });
}

// UNORM conversion of clears and shader output rounds the single-precision
// product to nearest even: 0.5 is 0 in a one-bit channel, 1.5 is 2 in a
// two-bit channel, and 0.3 * 15 (exactly 4.5 in single precision) is 4.
struct UnormLayout {
  DXGI_FORMAT Format;
  unsigned Bytes;
  // Shift and width of R, G, B and A; a zero width is an absent channel.
  std::array<std::pair<unsigned, unsigned>, 4> Channels;
};

HRESULT unormRounding(Context &Ctx) {
  const float Values[] = {0.5f,   0.50001f, 0.51f,   0.6f,    0.75f,  0.9f,
                          0.99f,  0.25f,    0.49f,   0.4999f, 0.125f, 0.375f,
                          0.625f, 0.875f,   0.0625f, 0.3f};
  constexpr UINT N = 16;
  const UnormLayout Layouts[] = {
      {DXGI_FORMAT_B5G5R5A1_UNORM, 2, {{{10, 5}, {5, 5}, {0, 5}, {15, 1}}}},
      {DXGI_FORMAT_B5G6R5_UNORM, 2, {{{11, 5}, {5, 6}, {0, 5}, {0, 0}}}},
      {DXGI_FORMAT_B4G4R4A4_UNORM, 2, {{{8, 4}, {4, 4}, {0, 4}, {12, 4}}}},
      {DXGI_FORMAT_R10G10B10A2_UNORM,
       4,
       {{{0, 10}, {10, 10}, {20, 10}, {30, 2}}}},
      {DXGI_FORMAT_R8G8B8A8_UNORM, 4, {{{0, 8}, {8, 8}, {16, 8}, {24, 8}}}},
      {DXGI_FORMAT_R16G16B16A16_UNORM,
       8,
       {{{0, 16}, {16, 16}, {32, 16}, {48, 16}}}}};
  HRESULT Status = S_OK;
  for (const UnormLayout &L : Layouts) {
    for (bool Draw : {false, true}) {
      Frame Frame(Ctx);
      ComPtr<ID3D12Resource> Target;
      HRESULT Result = Frame.begin();
      if (SUCCEEDED(Result))
        Result = Frame.texture(textureDesc(L.Format, N, 1), Target);
      PipelineShape Shape;
      Shape.Formats = {L.Format};
      ComPtr<ID3D12PipelineState> Pipeline;
      if (SUCCEEDED(Result))
        Result = createPipeline(Ctx, Shape, Pipeline);
      if (FAILED(Result))
        return Result;
      auto Handle = Frame.rtv(Target.Get(), nullptr);
      Frame.bind({Handle});
      for (UINT I = 0; I < N; ++I) {
        float V = Values[I];
        // Distinct values per channel so each width sees several ties.
        float C[4] = {V, 1.0f - V, V * 0.5f, V};
        if (!Draw) {
          D3D12_RECT R{LONG(I), 0, LONG(I + 1), 1};
          Frame.clear(Handle, C, &R);
        } else {
          Frame.values({Value::f(C[0], C[1], C[2], C[3])});
          Frame.area(N, 1, I, 0, I + 1, 1);
          Frame.draw(Pipeline.Get());
        }
      }
      Plane Got;
      Frame.transition(Target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
      Result = Frame.read(Target.Get(), 0, Got);
      if (SUCCEEDED(Result))
        Result = Frame.submit();
      if (FAILED(Result))
        return Result;
      for (UINT I = 0; I < N; ++I) {
        float V = Values[I];
        float C[4] = {V, 1.0f - V, V * 0.5f, V};
        std::uint64_t Want = 0, Mask = 0;
        for (unsigned Ch = 0; Ch < 4; ++Ch) {
          auto [Shift, Bits] = L.Channels[Ch];
          if (!Bits)
            continue;
          float Max = float((1u << Bits) - 1u);
          std::uint64_t Code = std::uint64_t(std::nearbyint(C[Ch] * Max));
          Want |= Code << Shift;
          Mask |= std::uint64_t((1u << Bits) - 1u) << Shift;
        }
        std::uint64_t Texel = 0;
        std::memcpy(&Texel, Got.at(I, 0, 0, L.Bytes), L.Bytes);
        if ((Texel & Mask) != Want) {
          std::fprintf(stderr,
                       "unorm rounding format %d %s %u: got %llx expected "
                       "%llx\n",
                       int(L.Format), Draw ? "draw" : "clear", I,
                       (unsigned long long)(Texel & Mask),
                       (unsigned long long)Want);
          Status = E_FAIL;
        }
      }
    }
  }
  return pass("render-target unorm rounding", Status);
}
HRESULT exerciseRenderTargetFormats(Context &Ctx) {
  HRESULT Status = unormRounding(Ctx);
  unsigned Passed = 0, Skipped = 0;
  for (const auto &F : targetFormats()) {
    bool Skip = false;
    if (FAILED(formatCase(Ctx, F, Skip)))
      Status = E_FAIL;
    else if (Skip)
      ++Skipped;
    else
      ++Passed;
  }
  return pass("render-target formats: " + std::to_string(Passed) +
                  " rendered, " + std::to_string(Skipped) + " withheld",
              Status);
}
} // namespace

bool isGraphicsBlendMode(const wchar_t *Mode) {
  for (const wchar_t *Known : {L"blend", L"logic-op", L"mrt", L"rt-formats"})
    if (std::wcscmp(Mode, Known) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline {blend|logic-op|mrt|rt-formats} PREFIX,
// where PREFIX-<Entry>.dxil holds each GraphicsBlend.hlsl entry.
HRESULT exerciseGraphicsBlend(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                              const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = createRoot(Ctx);
  if (FAILED(Result))
    return Result;
  if (std::wcscmp(Mode, L"blend") == 0)
    return exerciseBlend(Ctx);
  if (std::wcscmp(Mode, L"logic-op") == 0)
    return exerciseLogicOp(Ctx);
  if (std::wcscmp(Mode, L"mrt") == 0)
    return exerciseMRT(Ctx);
  if (std::wcscmp(Mode, L"rt-formats") == 0)
    return exerciseRenderTargetFormats(Ctx);
  return E_INVALIDARG;
}
