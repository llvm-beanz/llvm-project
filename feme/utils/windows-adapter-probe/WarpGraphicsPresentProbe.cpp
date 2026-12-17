//===- WarpGraphicsPresentProbe.cpp - Windowed presentation probes --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Public-API checks of presentation (group A of the W6 acceptance list),
// shared by the owned and stock WARP probes. Each case creates a real window
// and a DXGI swap chain on the WARP device's direct queue, clears each back
// buffer and draws a triangle over its top-left half, copies the back buffer
// to a readback buffer and presents it. The readback must hold the values the
// clear and the draw leave behind, and a capture of the window's client area
// must show them once the desktop compositor has taken the frame.
//
//===----------------------------------------------------------------------===//

#include <windows.h>

#include <d3d12.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsPresentMode(const wchar_t *Mode);
HRESULT exerciseGraphicsPresent(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                                const wchar_t *Mode, const wchar_t *Prefix);

namespace {
HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

// Fails a check whose public result differs from the one both drivers give.
HRESULT expect(const char *What, HRESULT Actual, HRESULT Expected) {
  if (Actual == Expected)
    return S_OK;
  std::fprintf(stderr, "%s returned 0x%08lx, expected 0x%08lx\n", What,
               static_cast<unsigned long>(Actual),
               static_cast<unsigned long>(Expected));
  return E_FAIL;
}

struct Color {
  float R, G, B, A;
};

// Window captures compare these through the compositor, so they use
// channels exactly representable in every presented format.
constexpr Color Palette[] = {
    {1.0f, 0.0f, 0.5f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f},
    {0.0f, 0.5f, 1.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 1.0f},
    {0.5f, 0.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f},
};
constexpr UINT PaletteSize = sizeof(Palette) / sizeof(Palette[0]);

float srgbEncode(float Linear) {
  return Linear <= 0.0031308f ? Linear * 12.92f
                              : 1.055f * std::pow(Linear, 1.0f / 2.4f) - 0.055f;
}

bool isSrgb(DXGI_FORMAT View) {
  return View == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
         View == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

float halfToFloat(std::uint16_t Half) {
  std::uint32_t Sign = (Half & 0x8000u) << 16;
  std::uint32_t Exponent = (Half >> 10) & 0x1f;
  std::uint32_t Mantissa = Half & 0x3ff;
  std::uint32_t Bits;
  if (!Exponent) {
    float Value = std::ldexp(static_cast<float>(Mantissa), -24);
    return Sign ? -Value : Value;
  }
  if (Exponent == 31)
    Bits = Sign | 0x7f800000u | (Mantissa << 13);
  else
    Bits = Sign | ((Exponent + 112) << 23) | (Mantissa << 13);
  float Value;
  std::memcpy(&Value, &Bits, sizeof(Value));
  return Value;
}

UINT texelBytes(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
}

// The stored RGBA of a back-buffer texel, as normalized floats.
void decode(DXGI_FORMAT Format, const unsigned char *Texel, float Out[4]) {
  switch (Format) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
    for (int I = 0; I < 4; ++I)
      Out[I] = Texel[I] / 255.0f;
    return;
  case DXGI_FORMAT_B8G8R8A8_UNORM:
    Out[0] = Texel[2] / 255.0f;
    Out[1] = Texel[1] / 255.0f;
    Out[2] = Texel[0] / 255.0f;
    Out[3] = Texel[3] / 255.0f;
    return;
  case DXGI_FORMAT_R10G10B10A2_UNORM: {
    std::uint32_t Bits;
    std::memcpy(&Bits, Texel, sizeof(Bits));
    for (int I = 0; I < 3; ++I)
      Out[I] = ((Bits >> (10 * I)) & 0x3ff) / 1023.0f;
    Out[3] = (Bits >> 30) / 3.0f;
    return;
  }
  case DXGI_FORMAT_R16G16B16A16_FLOAT: {
    std::uint16_t Halves[4];
    std::memcpy(Halves, Texel, sizeof(Halves));
    for (int I = 0; I < 4; ++I)
      Out[I] = halfToFloat(Halves[I]);
    return;
  }
  default:
    for (int I = 0; I < 4; ++I)
      Out[I] = -1.0f;
  }
}

float storedTolerance(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R10G10B10A2_UNORM:
    return 1.01f / 1023.0f;
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return 1.0e-3f;
  default:
    return 1.01f / 255.0f;
  }
}

// The value an RTV of format View stores for the linear channel C.
float stored(DXGI_FORMAT View, float C) {
  return isSrgb(View) ? srgbEncode(C) : C;
}

// The 8-bit value the compositor shows for a stored channel. FP16 swap
// chains default to the linear scRGB colour space, which the desktop
// encodes as sRGB; the others are shown as stored.
float displayed(DXGI_FORMAT Format, float Stored) {
  return 255.0f * (Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? srgbEncode(Stored)
                                                            : Stored);
}

// The triangle covers pixel centres with (x + 0.5) / W + (y + 0.5) / H < 1.
// Centres within a pixel and a half of that edge are not checked.
enum class Region { Clear, Triangle, Edge };
Region classify(UINT X, UINT Y, UINT W, UINT H) {
  double S = (X + 0.5) / W + (Y + 0.5) / H;
  double Margin = 1.5 / (W < H ? W : H);
  if (S < 1.0 - Margin)
    return Region::Triangle;
  if (S > 1.0 + Margin)
    return Region::Clear;
  return Region::Edge;
}

const char *formatName(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
    return "R8G8B8A8_UNORM";
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    return "R8G8B8A8_UNORM_SRGB";
  case DXGI_FORMAT_B8G8R8A8_UNORM:
    return "B8G8R8A8_UNORM";
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    return "B8G8R8A8_UNORM_SRGB";
  case DXGI_FORMAT_R10G10B10A2_UNORM:
    return "R10G10B10A2_UNORM";
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return "R16G16B16A16_FLOAT";
  default:
    return "?";
  }
}

const char *effectName(DXGI_SWAP_EFFECT Effect) {
  switch (Effect) {
  case DXGI_SWAP_EFFECT_DISCARD:
    return "discard";
  case DXGI_SWAP_EFFECT_SEQUENTIAL:
    return "sequential";
  case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
    return "flip-sequential";
  case DXGI_SWAP_EFFECT_FLIP_DISCARD:
    return "flip-discard";
  default:
    return "?";
  }
}

LRESULT CALLBACK windowProc(HWND Window, UINT Message, WPARAM W, LPARAM L) {
  return DefWindowProcW(Window, Message, W, L);
}

// A borderless, topmost, non-activating window whose client area is the
// whole window, so captures and swap-chain sizes agree.
struct Window {
  HWND Handle = nullptr;
  UINT Width = 0, Height = 0;

  ~Window() {
    if (Handle)
      DestroyWindow(Handle);
    pump();
  }

  static void pump() {
    MSG Message;
    while (PeekMessageW(&Message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&Message);
      DispatchMessageW(&Message);
    }
  }

  HRESULT create(UINT W, UINT H) {
    static const wchar_t *ClassName = L"FeMeWarpPresentProbe";
    WNDCLASSEXW Class{sizeof(Class)};
    Class.lpfnWndProc = windowProc;
    Class.hInstance = GetModuleHandleW(nullptr);
    Class.lpszClassName = ClassName;
    Class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&Class) &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
      return check("RegisterClassExW", HRESULT_FROM_WIN32(GetLastError()));
    // Spread concurrent probes so their windows rarely overlap.
    int Offset = static_cast<int>(GetCurrentProcessId() % 16) * 24;
    Handle = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, ClassName,
        L"FeMe WARP present probe", WS_POPUP, 40 + Offset, 40 + Offset,
        static_cast<int>(W), static_cast<int>(H), nullptr, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    if (!Handle)
      return check("CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));
    ShowWindow(Handle, SW_SHOWNOACTIVATE);
    UpdateWindow(Handle);
    Width = W;
    Height = H;
    pump();
    return S_OK;
  }

  HRESULT resize(UINT W, UINT H) {
    if (!SetWindowPos(Handle, nullptr, 0, 0, static_cast<int>(W),
                      static_cast<int>(H),
                      SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE))
      return check("SetWindowPos", HRESULT_FROM_WIN32(GetLastError()));
    Width = W;
    Height = H;
    pump();
    RECT Client{};
    GetClientRect(Handle, &Client);
    if (UINT(Client.right) != W || UINT(Client.bottom) != H)
      return check("Window client size", E_FAIL);
    return S_OK;
  }

  // The composed client area, top-down BGRA.
  HRESULT capture(std::vector<std::uint32_t> &Pixels) {
    HDC Screen = GetDC(nullptr);
    HDC Memory = CreateCompatibleDC(Screen);
    BITMAPINFO Info{};
    Info.bmiHeader.biSize = sizeof(Info.bmiHeader);
    Info.bmiHeader.biWidth = static_cast<LONG>(Width);
    Info.bmiHeader.biHeight = -static_cast<LONG>(Height);
    Info.bmiHeader.biPlanes = 1;
    Info.bmiHeader.biBitCount = 32;
    Info.bmiHeader.biCompression = BI_RGB;
    void *Bits = nullptr;
    HBITMAP Bitmap =
        CreateDIBSection(Screen, &Info, DIB_RGB_COLORS, &Bits, nullptr, 0);
    HRESULT Result = Bitmap && Memory ? S_OK : E_OUTOFMEMORY;
    HGDIOBJ Old = nullptr;
    if (SUCCEEDED(Result)) {
      Old = SelectObject(Memory, Bitmap);
      if (!PrintWindow(Handle, Memory, PW_CLIENTONLY | PW_RENDERFULLCONTENT))
        Result = E_FAIL;
      GdiFlush();
    }
    if (SUCCEEDED(Result)) {
      Pixels.resize(size_t(Width) * Height);
      std::memcpy(Pixels.data(), Bits, Pixels.size() * sizeof(Pixels[0]));
    }
    if (Old)
      SelectObject(Memory, Old);
    if (Bitmap)
      DeleteObject(Bitmap);
    if (Memory)
      DeleteDC(Memory);
    ReleaseDC(nullptr, Screen);
    return Result;
  }
};

// Presentation needs an interactive, composed desktop. Without one the probe
// reports UNSUPPORTED and fails rather than passing.
HRESULT checkDesktop() {
  HWINSTA Station = GetProcessWindowStation();
  USEROBJECTFLAGS Flags{};
  BOOL Composed = FALSE;
  HDESK Input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  bool Interactive = Station &&
                     GetUserObjectInformationW(Station, UOI_FLAGS, &Flags,
                                               sizeof(Flags), nullptr) &&
                     (Flags.dwFlags & WSF_VISIBLE) && Input;
  if (Input)
    CloseDesktop(Input);
  if (!Interactive || FAILED(DwmIsCompositionEnabled(&Composed)) || !Composed) {
    std::printf("Graphics present UNSUPPORTED: no interactive composed "
                "desktop\n");
    return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
  }
  return S_OK;
}

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  ComPtr<IDXGIFactory4> Factory;
  ComPtr<ID3D12RootSignature> Root;
  std::vector<unsigned char> VS, PS;
  std::vector<std::pair<DXGI_FORMAT, ComPtr<ID3D12PipelineState>>> Pipelines;
  ComPtr<ID3D12DescriptorHeap> Targets;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12Fence> Fence;
  UINT64 FenceValue = 0;
  HANDLE Event = nullptr;
  UINT Frame = 0;

  ~Context() {
    if (Event)
      CloseHandle(Event);
  }

  HRESULT read(const wchar_t *Entry, std::vector<unsigned char> &Bytes) {
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    unsigned char Buffer[4096];
    size_t Count;
    while ((Count = std::fread(Buffer, 1, sizeof(Buffer), Input)) != 0)
      Bytes.insert(Bytes.end(), Buffer, Buffer + Count);
    std::fclose(Input);
    return S_OK;
  }

  HRESULT init() {
    HRESULT Result = checkDesktop();
    if (FAILED(Result))
      return Result;
    // Captures and swap chains count physical pixels.
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Result = check("CreateDXGIFactory2",
                   CreateDXGIFactory2(0, IID_PPV_ARGS(&Factory)));
    D3D12_ROOT_PARAMETER Param{};
    Param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Param.Constants = {0, 0, 4};
    Param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC RootDesc{1, &Param};
    ComPtr<ID3DBlob> Blob, Error;
    if (SUCCEEDED(Result))
      Result =
          check("Serialize present root",
                D3D12SerializeRootSignature(
                    &RootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("CreateRootSignature",
                     Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
    if (SUCCEEDED(Result))
      Result = read(L"TriVS", VS);
    if (SUCCEEDED(Result))
      Result = read(L"TriPS", PS);
    D3D12_DESCRIPTOR_HEAP_DESC HeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (SUCCEEDED(Result))
      Result = check(
          "CreateDescriptorHeap",
          Device->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&Targets)));
    if (SUCCEEDED(Result))
      Result =
          check("CreateCommandAllocator",
                Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    if (SUCCEEDED(Result))
      Result = check("Close", List->Close());
    if (SUCCEEDED(Result))
      Result =
          check("CreateFence", Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                   IID_PPV_ARGS(&Fence)));
    if (SUCCEEDED(Result)) {
      Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (!Event)
        Result = check("CreateEventW", HRESULT_FROM_WIN32(GetLastError()));
    }
    return Result;
  }

  HRESULT pipeline(DXGI_FORMAT View, ID3D12PipelineState *&Out) {
    for (auto &[Format, State] : Pipelines)
      if (Format == View) {
        Out = State.Get();
        return S_OK;
      }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    Desc.VS = {VS.data(), VS.size()};
    Desc.PS = {PS.data(), PS.size()};
    Desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
        D3D12_COLOR_WRITE_ENABLE_ALL;
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.NumRenderTargets = 1;
    Desc.RTVFormats[0] = View;
    Desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> State;
    HRESULT Result =
        check("CreateGraphicsPipelineState",
              Device->CreateGraphicsPipelineState(&Desc, IID_PPV_ARGS(&State)));
    if (FAILED(Result))
      return Result;
    Out = State.Get();
    Pipelines.emplace_back(View, std::move(State));
    return S_OK;
  }

  HRESULT wait() {
    HRESULT Result = check("Signal", Queue->Signal(Fence.Get(), ++FenceValue));
    if (SUCCEEDED(Result))
      Result = check("SetEventOnCompletion",
                     Fence->SetEventOnCompletion(FenceValue, Event));
    if (SUCCEEDED(Result) && WaitForSingleObject(Event, 10000) != WAIT_OBJECT_0)
      Result = check("Fence wait", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
    return Result;
  }

  HRESULT swapChain(Window &Win, DXGI_SWAP_EFFECT Effect, DXGI_FORMAT Format,
                    UINT Buffers, UINT Flags, ComPtr<IDXGISwapChain3> &Out) {
    DXGI_SWAP_CHAIN_DESC1 Desc{};
    Desc.Width = Win.Width;
    Desc.Height = Win.Height;
    Desc.Format = Format;
    Desc.SampleDesc.Count = 1;
    Desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    Desc.BufferCount = Buffers;
    Desc.Scaling = DXGI_SCALING_NONE;
    Desc.SwapEffect = Effect;
    Desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    Desc.Flags = Flags;
    ComPtr<IDXGISwapChain1> Chain;
    HRESULT Result =
        check("CreateSwapChainForHwnd",
              Factory->CreateSwapChainForHwnd(Queue, Win.Handle, &Desc, nullptr,
                                              nullptr, &Chain));
    if (SUCCEEDED(Result))
      Result = check(
          "MakeWindowAssociation",
          Factory->MakeWindowAssociation(Win.Handle, DXGI_MWA_NO_ALT_ENTER));
    if (SUCCEEDED(Result))
      Result = check("Query IDXGISwapChain3", Chain.As(&Out));
    return Result;
  }

  // Renders frame number Frame into the current back buffer of Chain, reads
  // it back, presents it and checks the readback and then the window.
  HRESULT frame(const char *Case, Window &Win, IDXGISwapChain3 *Chain,
                DXGI_FORMAT View, UINT SyncInterval, UINT PresentFlags = 0) {
    DXGI_SWAP_CHAIN_DESC1 Desc{};
    HRESULT Result = check("GetDesc1", Chain->GetDesc1(&Desc));
    if (FAILED(Result))
      return Result;
    const Color Clear = Palette[Frame % PaletteSize];
    const Color Tri = Palette[(Frame + 1) % PaletteSize];
    ++Frame;
    UINT Index = Chain->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> Back;
    Result = check("GetBuffer", Chain->GetBuffer(Index, IID_PPV_ARGS(&Back)));
    if (FAILED(Result))
      return Result;
    D3D12_RESOURCE_DESC BackDesc = Back->GetDesc();
    if (BackDesc.Width != Desc.Width || BackDesc.Height != Desc.Height ||
        BackDesc.Format != Desc.Format || BackDesc.MipLevels != 1 ||
        BackDesc.DepthOrArraySize != 1 ||
        !(BackDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
      return check("Back buffer description", E_FAIL);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT64 Bytes = 0;
    Device->GetCopyableFootprints(&BackDesc, 0, 1, 0, &Footprint, nullptr,
                                  nullptr, &Bytes);
    D3D12_HEAP_PROPERTIES ReadHeap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC BufferDesc{};
    BufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    BufferDesc.Width = Bytes;
    BufferDesc.Height = 1;
    BufferDesc.DepthOrArraySize = 1;
    BufferDesc.MipLevels = 1;
    BufferDesc.SampleDesc.Count = 1;
    BufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> Readback;
    Result = check("CreateCommittedResource readback",
                   Device->CreateCommittedResource(
                       &ReadHeap, D3D12_HEAP_FLAG_NONE, &BufferDesc,
                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                       IID_PPV_ARGS(&Readback)));
    ID3D12PipelineState *State = nullptr;
    if (SUCCEEDED(Result))
      Result = pipeline(View, State);
    if (SUCCEEDED(Result))
      Result = check("Reset allocator", Allocator->Reset());
    if (SUCCEEDED(Result))
      Result = check("Reset list", List->Reset(Allocator.Get(), State));
    if (FAILED(Result))
      return Result;
    D3D12_RENDER_TARGET_VIEW_DESC RTV{};
    RTV.Format = View;
    RTV.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE Target =
        Targets->GetCPUDescriptorHandleForHeapStart();
    Device->CreateRenderTargetView(Back.Get(), &RTV, Target);
    auto transition = [&](D3D12_RESOURCE_STATES Before,
                          D3D12_RESOURCE_STATES After) {
      D3D12_RESOURCE_BARRIER Barrier{};
      Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      Barrier.Transition = {Back.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            Before, After};
      List->ResourceBarrier(1, &Barrier);
    };
    transition(D3D12_RESOURCE_STATE_PRESENT,
               D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float ClearValue[4] = {Clear.R, Clear.G, Clear.B, Clear.A};
    List->ClearRenderTargetView(Target, ClearValue, 0, nullptr);
    List->OMSetRenderTargets(1, &Target, FALSE, nullptr);
    List->SetGraphicsRootSignature(Root.Get());
    List->SetGraphicsRoot32BitConstants(0, 4, &Tri, 0);
    D3D12_VIEWPORT Viewport{0.0f, 0.0f, float(Desc.Width), float(Desc.Height),
                            0.0f, 1.0f};
    D3D12_RECT Scissor{0, 0, LONG(Desc.Width), LONG(Desc.Height)};
    List->RSSetViewports(1, &Viewport);
    List->RSSetScissorRects(1, &Scissor);
    List->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    List->DrawInstanced(3, 1, 0, 0);
    transition(D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION Dst{Readback.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = Footprint;
    D3D12_TEXTURE_COPY_LOCATION Src{Back.Get(),
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = 0;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    transition(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    Result = check("Close", List->Close());
    if (SUCCEEDED(Result)) {
      ID3D12CommandList *Lists[] = {List.Get()};
      Queue->ExecuteCommandLists(1, Lists);
      Result = check("Present", Chain->Present(SyncInterval, PresentFlags));
    }
    if (SUCCEEDED(Result))
      Result = wait();
    if (SUCCEEDED(Result))
      Result = verifyReadback(Case, Readback.Get(), Footprint, Desc, View,
                              Clear, Tri);
    if (SUCCEEDED(Result))
      Result = verifyWindow(Case, Win, Desc, View, Clear, Tri);
    return Result;
  }

  HRESULT verifyReadback(const char *Case, ID3D12Resource *Readback,
                         const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &Footprint,
                         const DXGI_SWAP_CHAIN_DESC1 &Desc, DXGI_FORMAT View,
                         const Color &Clear, const Color &Tri) {
    void *Mapped = nullptr;
    D3D12_RANGE Range{0, SIZE_T(Readback->GetDesc().Width)};
    HRESULT Result = check("Map readback", Readback->Map(0, &Range, &Mapped));
    if (FAILED(Result))
      return Result;
    const float Tolerance = storedTolerance(Desc.Format);
    UINT Checked[2] = {0, 0};
    for (UINT Y = 0; Y < Desc.Height && SUCCEEDED(Result); ++Y)
      for (UINT X = 0; X < Desc.Width; ++X) {
        Region R = classify(X, Y, Desc.Width, Desc.Height);
        if (R == Region::Edge)
          continue;
        const Color &C = R == Region::Triangle ? Tri : Clear;
        const float Expected[4] = {stored(View, C.R), stored(View, C.G),
                                   stored(View, C.B), C.A};
        float Actual[4];
        decode(Desc.Format,
               static_cast<const unsigned char *>(Mapped) +
                   SIZE_T(Y) * Footprint.Footprint.RowPitch +
                   SIZE_T(X) * texelBytes(Desc.Format),
               Actual);
        for (int I = 0; I < 4; ++I)
          if (std::fabs(Actual[I] - Expected[I]) > Tolerance) {
            std::fprintf(stderr,
                         "%s frame %u readback (%u, %u) channel %d: %f, "
                         "expected %f\n",
                         Case, Frame - 1, X, Y, I, Actual[I], Expected[I]);
            Result = E_FAIL;
            break;
          }
        if (FAILED(Result))
          break;
        ++Checked[R == Region::Triangle];
      }
    D3D12_RANGE Written{0, 0};
    Readback->Unmap(0, &Written);
    if (SUCCEEDED(Result) && (!Checked[0] || !Checked[1]))
      Result = check("Readback coverage", E_FAIL);
    return Result;
  }

  // The compositor shows a flip-model frame after it is presented and
  // composed, so captures retry for up to two seconds.
  HRESULT verifyWindow(const char *Case, Window &Win,
                       const DXGI_SWAP_CHAIN_DESC1 &Desc, DXGI_FORMAT View,
                       const Color &Clear, const Color &Tri) {
    std::vector<std::uint32_t> Pixels;
    char Detail[256] = "no capture";
    for (int Attempt = 0; Attempt < 120; ++Attempt) {
      Window::pump();
      DwmFlush();
      if (FAILED(Win.capture(Pixels))) {
        std::snprintf(Detail, sizeof(Detail), "PrintWindow failed");
        Sleep(16);
        continue;
      }
      bool Match = true;
      for (UINT Y = 0; Y < Win.Height && Match; ++Y)
        for (UINT X = 0; X < Win.Width; ++X) {
          Region R = classify(X, Y, Desc.Width, Desc.Height);
          if (R == Region::Edge)
            continue;
          const Color &C = R == Region::Triangle ? Tri : Clear;
          std::uint32_t P = Pixels[size_t(Y) * Win.Width + X];
          const float Actual[3] = {float((P >> 16) & 0xff),
                                   float((P >> 8) & 0xff), float(P & 0xff)};
          const float Channels[3] = {C.R, C.G, C.B};
          for (int I = 0; I < 3; ++I) {
            float Expected = displayed(Desc.Format, stored(View, Channels[I]));
            if (std::fabs(Actual[I] - Expected) > 3.0f) {
              std::snprintf(Detail, sizeof(Detail),
                            "(%u, %u) channel %d: %.0f, expected %.1f", X, Y, I,
                            Actual[I], Expected);
              Match = false;
              break;
            }
          }
          if (!Match)
            break;
        }
      if (Match)
        return S_OK;
      Sleep(16);
    }
    std::fprintf(stderr, "%s frame %u window capture %s\n", Case, Frame - 1,
                 Detail);
    return E_FAIL;
  }

  HRESULT pass(const char *Case, HRESULT Result) {
    if (SUCCEEDED(Result))
      Result = check("Device health", Device->GetDeviceRemovedReason());
    if (SUCCEEDED(Result))
      std::printf("Graphics %s PASS\n", Case);
    else
      std::fprintf(stderr, "Graphics %s FAIL\n", Case);
    return Result;
  }
};

constexpr UINT BaseWidth = 192, BaseHeight = 128;

struct FormatCase {
  DXGI_FORMAT Buffer, View;
};
constexpr FormatCase Formats[] = {
    {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM},
    {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB},
    {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM},
    {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB},
    {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM},
    {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT},
};

// Both flip models in every display format: four frames each, alternating
// synchronized and immediate presents, through two and three buffers.
HRESULT exerciseFlip(Context &Ctx) {
  HRESULT Result = S_OK;
  for (DXGI_SWAP_EFFECT Effect :
       {DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL})
    for (const FormatCase &F : Formats)
      for (UINT Buffers : {2u, 3u}) {
        char Case[128];
        std::snprintf(Case, sizeof(Case), "present-%s-%s-%ux",
                      effectName(Effect), formatName(F.View), Buffers);
        Window Win;
        ComPtr<IDXGISwapChain3> Chain;
        Result = Win.create(BaseWidth, BaseHeight);
        if (SUCCEEDED(Result))
          Result = Ctx.swapChain(Win, Effect, F.Buffer, Buffers, 0, Chain);
        for (UINT I = 0; I < 4 && SUCCEEDED(Result); ++I)
          Result = Ctx.frame(Case, Win, Chain.Get(), F.View, I & 1);
        Result = Ctx.pass(Case, Result);
        if (FAILED(Result))
          return Result;
      }
  return Result;
}

// ResizeBuffers to new sizes, buffer counts and formats, with frames
// before and after each.
HRESULT exerciseResize(Context &Ctx) {
  const char *Case = "present-resize";
  Window Win;
  ComPtr<IDXGISwapChain3> Chain;
  HRESULT Result = Win.create(BaseWidth, BaseHeight);
  if (SUCCEEDED(Result))
    Result = Ctx.swapChain(Win, DXGI_SWAP_EFFECT_FLIP_DISCARD,
                           DXGI_FORMAT_R8G8B8A8_UNORM, 2, 0, Chain);
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I)
    Result = Ctx.frame(Case, Win, Chain.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 1);
  struct Step {
    UINT Width, Height, Buffers;
    DXGI_FORMAT Format, View;
    bool Explicit;
  };
  const Step Steps[] = {
      {256, 160, 0, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R8G8B8A8_UNORM, true},
      {224, 144, 3, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
       false},
      {128, 96, 2, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM,
       true},
      {200, 136, 4, DXGI_FORMAT_R16G16B16A16_FLOAT,
       DXGI_FORMAT_R16G16B16A16_FLOAT, true},
      {BaseWidth, BaseHeight, 2, DXGI_FORMAT_R8G8B8A8_UNORM,
       DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true},
  };
  UINT Buffers = 2;
  for (const Step &S : Steps) {
    if (FAILED(Result))
      break;
    Result = Win.resize(S.Width, S.Height);
    // A zero size takes the window's client size.
    if (SUCCEEDED(Result))
      Result =
          check("ResizeBuffers",
                Chain->ResizeBuffers(S.Buffers, S.Explicit ? S.Width : 0,
                                     S.Explicit ? S.Height : 0, S.Format, 0));
    // ResizeBuffers keeps the chain's colour space, so a chain resized to
    // FP16 is shown as gamma-encoded until it is set to linear scRGB.
    if (SUCCEEDED(Result))
      Result = check(
          "SetColorSpace1",
          Chain->SetColorSpace1(S.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
                                    ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                    : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    if (S.Buffers)
      Buffers = S.Buffers;
    DXGI_SWAP_CHAIN_DESC1 Desc{};
    if (SUCCEEDED(Result))
      Result = check("GetDesc1", Chain->GetDesc1(&Desc));
    if (SUCCEEDED(Result) &&
        (Desc.Width != S.Width || Desc.Height != S.Height ||
         Desc.BufferCount != Buffers ||
         (S.Format != DXGI_FORMAT_UNKNOWN && Desc.Format != S.Format))) {
      std::fprintf(stderr, "Resized to %ux%u x%u, expected %ux%u x%u\n",
                   Desc.Width, Desc.Height, Desc.BufferCount, S.Width, S.Height,
                   Buffers);
      Result = E_FAIL;
    }
    ComPtr<ID3D12Resource> Beyond;
    if (SUCCEEDED(Result))
      Result = expect("GetBuffer past the count",
                      Chain->GetBuffer(Buffers, IID_PPV_ARGS(&Beyond)),
                      DXGI_ERROR_INVALID_CALL);
    for (UINT I = 0; I < 3 && SUCCEEDED(Result); ++I)
      Result = Ctx.frame(Case, Win, Chain.Get(), S.View, I & 1);
  }
  return Ctx.pass(Case, Result);
}

// Bitblt-model swap chains: D3D12 refuses the DISCARD and SEQUENTIAL
// effects before reaching the driver, so both drivers return
// DXGI_ERROR_INVALID_CALL; a flip-model chain on the same window then works.
HRESULT exerciseBlt(Context &Ctx) {
  const char *Case = "present-blt";
  Window Win;
  HRESULT Result = Win.create(BaseWidth, BaseHeight);
  for (DXGI_SWAP_EFFECT Effect :
       {DXGI_SWAP_EFFECT_DISCARD, DXGI_SWAP_EFFECT_SEQUENTIAL}) {
    if (FAILED(Result))
      break;
    DXGI_SWAP_CHAIN_DESC Desc{};
    Desc.BufferDesc.Width = BaseWidth;
    Desc.BufferDesc.Height = BaseHeight;
    Desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    Desc.SampleDesc.Count = 1;
    Desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    Desc.BufferCount = 1;
    Desc.OutputWindow = Win.Handle;
    Desc.Windowed = TRUE;
    Desc.SwapEffect = Effect;
    ComPtr<IDXGISwapChain> Chain;
    Result = expect(effectName(Effect),
                    Ctx.Factory->CreateSwapChain(Ctx.Queue, &Desc, &Chain),
                    DXGI_ERROR_INVALID_CALL);
  }
  ComPtr<IDXGISwapChain3> Chain;
  if (SUCCEEDED(Result))
    Result = Ctx.swapChain(Win, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL,
                           DXGI_FORMAT_B8G8R8A8_UNORM, 2, 0, Chain);
  for (UINT I = 0; I < 2 && SUCCEEDED(Result); ++I)
    Result = Ctx.frame(Case, Win, Chain.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, 1);
  return Ctx.pass(Case, Result);
}

// Swap-chain queries, test presents, rotation, colour spaces, frame-latency
// waits and tearing presents, with the answers both drivers give.
HRESULT exerciseQueries(Context &Ctx) {
  const char *Case = "present-queries";
  Window Win;
  ComPtr<IDXGISwapChain3> Chain;
  BOOL Tearing = FALSE;
  ComPtr<IDXGIFactory5> Factory5;
  HRESULT Result = check("Query IDXGIFactory5", Ctx.Factory.As(&Factory5));
  if (SUCCEEDED(Result))
    Result =
        check("CheckFeatureSupport tearing",
              Factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                            &Tearing, sizeof(Tearing)));
  UINT Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
               (Tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
  if (SUCCEEDED(Result))
    Result = Win.create(BaseWidth, BaseHeight);
  if (SUCCEEDED(Result))
    Result = Ctx.swapChain(Win, DXGI_SWAP_EFFECT_FLIP_DISCARD,
                           DXGI_FORMAT_R16G16B16A16_FLOAT, 2, Flags, Chain);
  BOOL Fullscreen = TRUE;
  ComPtr<IDXGIOutput> Target;
  if (SUCCEEDED(Result))
    Result = check("GetFullscreenState",
                   Chain->GetFullscreenState(&Fullscreen, &Target));
  if (SUCCEEDED(Result) && (Fullscreen || Target))
    Result = check("Windowed state", E_FAIL);
  // The WARP adapter has no outputs, so neither driver can go fullscreen.
  if (SUCCEEDED(Result) && Chain->SetFullscreenState(TRUE, nullptr) !=
                               DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
    Result = check("SetFullscreenState unavailable", E_FAIL);
  ComPtr<IDXGIOutput> Output;
  if (SUCCEEDED(Result) &&
      Chain->GetContainingOutput(&Output) != DXGI_ERROR_UNSUPPORTED)
    Result = check("GetContainingOutput unsupported", E_FAIL);
  // A composition swap chain presents without a window.
  ComPtr<IDXGISwapChain1> Composition;
  if (SUCCEEDED(Result)) {
    DXGI_SWAP_CHAIN_DESC1 Desc{};
    Desc.Width = Desc.Height = 64;
    Desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    Desc.SampleDesc.Count = 1;
    Desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    Desc.BufferCount = 2;
    Desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    Desc.Scaling = DXGI_SCALING_STRETCH;
    Desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    Result = check("CreateSwapChainForComposition",
                   Ctx.Factory->CreateSwapChainForComposition(
                       Ctx.Queue, &Desc, nullptr, &Composition));
  }
  if (SUCCEEDED(Result))
    Result = check("Composition Present", Composition->Present(0, 0));
  DXGI_MODE_ROTATION Rotation = DXGI_MODE_ROTATION_UNSPECIFIED;
  if (SUCCEEDED(Result))
    Result = check("GetRotation", Chain->GetRotation(&Rotation));
  if (SUCCEEDED(Result) && Rotation != DXGI_MODE_ROTATION_IDENTITY)
    Result = check("Identity rotation", E_FAIL);
  if (SUCCEEDED(Result))
    Result =
        check("SetRotation", Chain->SetRotation(DXGI_MODE_ROTATION_IDENTITY));
  UINT Support = 0;
  if (SUCCEEDED(Result))
    Result = check("CheckColorSpaceSupport scRGB",
                   Chain->CheckColorSpaceSupport(
                       DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &Support));
  if (SUCCEEDED(Result) &&
      !(Support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
    Result = check("scRGB present support", E_FAIL);
  if (SUCCEEDED(Result))
    Result =
        check("SetColorSpace1 scRGB",
              Chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
  if (SUCCEEDED(Result))
    Result = check("SetMaximumFrameLatency", Chain->SetMaximumFrameLatency(2));
  HANDLE Latency =
      SUCCEEDED(Result) ? Chain->GetFrameLatencyWaitableObject() : nullptr;
  if (SUCCEEDED(Result) && !Latency)
    Result = check("GetFrameLatencyWaitableObject", E_FAIL);
  for (UINT I = 0; I < 4 && SUCCEEDED(Result); ++I) {
    if (WaitForSingleObject(Latency, 5000) != WAIT_OBJECT_0)
      Result = check("Frame latency wait", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
    // Tearing presents need sync interval 0.
    if (SUCCEEDED(Result))
      Result =
          Ctx.frame(Case, Win, Chain.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 0,
                    Tearing && (I & 1) ? DXGI_PRESENT_ALLOW_TEARING : 0);
  }
  if (Latency)
    CloseHandle(Latency);
  // A test present checks occlusion without presenting.
  if (SUCCEEDED(Result))
    Result = check("Present test", Chain->Present(0, DXGI_PRESENT_TEST));
  UINT Count = 0;
  if (SUCCEEDED(Result))
    Result = check("GetLastPresentCount", Chain->GetLastPresentCount(&Count));
  if (SUCCEEDED(Result) && Count != 4) {
    std::fprintf(stderr, "Last present count %u, expected 4\n", Count);
    Result = E_FAIL;
  }
  return Ctx.pass(Case, Result);
}

struct ModeEntry {
  const wchar_t *Name;
  HRESULT (*Run)(Context &);
};
constexpr ModeEntry Modes[] = {
    {L"present-flip", exerciseFlip},
    {L"present-resize", exerciseResize},
    {L"present-blt", exerciseBlt},
    {L"present-queries", exerciseQueries},
};
} // namespace

bool isGraphicsPresentMode(const wchar_t *Mode) {
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return true;
  return false;
}

// --[reference-]graphics-pipeline MODE PREFIX, where PREFIX-<Entry>.dxil
// holds each GraphicsPresent.hlsl entry.
HRESULT exerciseGraphicsPresent(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                                const wchar_t *Mode, const wchar_t *Prefix) {
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return Result;
  for (const ModeEntry &M : Modes)
    if (std::wcscmp(Mode, M.Name) == 0)
      return M.Run(Ctx);
  return E_INVALIDARG;
}
