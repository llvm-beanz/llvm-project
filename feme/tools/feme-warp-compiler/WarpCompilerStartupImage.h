//===- WarpCompilerStartupImage.h - Admitted launch images --------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERSTARTUPIMAGE_H
#define FEME_TOOLS_WARPCOMPILERSTARTUPIMAGE_H

#include "WarpCompilerMemory.h"
#include "WarpCompilerNative.h"
#include "WarpTransportStorage.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <utility>

namespace feme::warp {
/// Callbacks are captured by value. Any cleanup counter must outlive the image.
struct CompilerStartupImage {
  struct Dependency {
    HANDLE File = INVALID_HANDLE_VALUE;
    HMODULE Module = nullptr;
    BY_HANDLE_FILE_INFORMATION Identity{};
    SIZE_T Bytes = 0;
  };
  FeMeWarpMemoryCallbacks Memory;
  feme::warp::CompilerMemoryTransferCallback Transfer;
  feme::warp::CompilerMemoryLease Charge;
  HANDLE File = INVALID_HANDLE_VALUE;
  SIZE_T ImageBytes = 0, StackBytes = 0;
  SIZE_T DLLBytes = 0;
  std::array<Dependency, 64> DLLs{};
  unsigned DLLCount = 0;
  bool KeepPins = false;
  /// When false, image, stack and inspection extents are worker-side address
  /// space bounded by the worker job, so they are not charged to Memory.
  bool ChargeExtents = true;
  unsigned *CleanupCounter;
  CompilerStartupImage(const FeMeWarpMemoryCallbacks &Memory,
                       CompilerMemoryTransferCallback Transfer,
                       unsigned *CleanupCounter = nullptr)
      : Memory(Memory), Transfer(Transfer), CleanupCounter(CleanupCounter) {}
  CompilerStartupImage(const CompilerStartupImage &) = delete;
  void retainUnretired() {
    Charge.retainLeakedBacking();
    // Keep the file pin alive while worker retirement remains unverified.
    KeepPins = true;
  }
  ~CompilerStartupImage() {
    if (KeepPins)
      return;
    for (unsigned I = 0; I < DLLCount; ++I) {
      if (DLLs[I].Module && !FreeLibrary(DLLs[I].Module)) {
        detail::error("Release worker dependency reference");
        if (CleanupCounter)
          ++*CleanupCounter;
        Charge.retainLeakedBacking();
      }
      if (DLLs[I].File != INVALID_HANDLE_VALUE && !CloseHandle(DLLs[I].File)) {
        detail::error("Close pinned worker dependency");
        if (CleanupCounter)
          ++*CleanupCounter;
        Charge.retainLeakedBacking();
      }
    }
    if (File != INVALID_HANDLE_VALUE && !CloseHandle(File)) {
      detail::error("Close pinned worker image");
      if (CleanupCounter)
        ++*CleanupCounter;
      Charge.retainLeakedBacking();
    }
  }

  static HRESULT read(HANDLE File, UINT64 FileBytes, UINT64 Offset, void *Data,
                      DWORD Bytes) {
    if (Offset > FileBytes || Bytes > FileBytes - Offset)
      return detail::imageFailure("Truncated worker image headers");
    LARGE_INTEGER Position{};
    Position.QuadPart = Offset;
    DWORD Read = 0;
    if (!SetFilePointerEx(File, Position, nullptr, FILE_BEGIN) ||
        !ReadFile(File, Data, Bytes, &Read, nullptr))
      return detail::nativeFailure("Read pinned worker image");
    if (Read != Bytes)
      return detail::imageFailure("Incomplete worker image headers");
    return S_OK;
  }

  static HRESULT extents(HANDLE File, SIZE_T &Image, SIZE_T &Stack,
                         bool Library = false) {
    LARGE_INTEGER FileSize{};
    if (!GetFileSizeEx(File, &FileSize))
      return detail::nativeFailure("Size pinned worker image");
    IMAGE_DOS_HEADER DOS{};
    IMAGE_NT_HEADERS64 NT{};
    if (FileSize.QuadPart < 0)
      return detail::imageFailure("Invalid worker image size");
    auto Result = read(File, FileSize.QuadPart, 0, &DOS, sizeof(DOS));
    if (Result)
      return Result;
    if (DOS.e_magic != IMAGE_DOS_SIGNATURE || DOS.e_lfanew < LONG(sizeof(DOS)))
      return detail::imageFailure("Invalid worker DOS headers");
    Result = read(File, FileSize.QuadPart, DOS.e_lfanew, &NT, sizeof(NT));
    if (Result)
      return Result;
    SYSTEM_INFO System{};
    GetSystemInfo(&System);
    auto Alignment = SIZE_T(System.dwAllocationGranularity);
    auto Maximum = std::numeric_limits<SIZE_T>::max();
    const auto &Optional = NT.OptionalHeader;
    if (NT.Signature != IMAGE_NT_SIGNATURE ||
        NT.FileHeader.SizeOfOptionalHeader < sizeof(Optional) ||
        Optional.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        !Optional.SizeOfImage || (!Library && !Optional.SizeOfStackReserve) ||
        (Library && !(NT.FileHeader.Characteristics & IMAGE_FILE_DLL)) ||
        Optional.SizeOfStackCommit > Optional.SizeOfStackReserve ||
        !Alignment || Optional.SizeOfStackReserve > Maximum - Alignment + 1 ||
        Optional.SizeOfImage > Maximum - Alignment + 1) {
      return detail::imageFailure("Invalid worker image or stack extents");
    }
    Image = detail::allocationBytes(Optional.SizeOfImage);
    Stack = detail::allocationBytes(Optional.SizeOfStackReserve);
    if (Image > Maximum - Stack)
      return detail::imageFailure("Overflowed worker startup extents");
    return S_OK;
  }

  static bool sameFile(const BY_HANDLE_FILE_INFORMATION &A,
                       const BY_HANDLE_FILE_INFORMATION &B) {
    return A.dwVolumeSerialNumber == B.dwVolumeSerialNumber &&
           A.nFileIndexHigh == B.nFileIndexHigh &&
           A.nFileIndexLow == B.nFileIndexLow;
  }

  HRESULT addDependency(const char *Name) {
    if (!*Name)
      return detail::imageFailure("Empty worker dependency name");
    struct Reference {
      unsigned *CleanupCounter;
      HMODULE Value = nullptr;
      ~Reference() {
        if (Value && !FreeLibrary(Value)) {
          detail::error("Release inspected dependency reference");
          if (CleanupCounter)
            ++*CleanupCounter;
        }
      }
    } Module{CleanupCounter};
    constexpr SIZE_T PathCapacity = 32768;
    transport::TransportStorage PathStorage(CleanupCounter);
    auto Result = PathStorage.reserve(&Memory, PathCapacity * sizeof(wchar_t));
    if (Result)
      return Result;
    auto *Path = reinterpret_cast<wchar_t *>(PathStorage.Data);
    if (GetModuleHandleExA(0, Name, &Module.Value)) {
      for (unsigned I = 0; I < DLLCount; ++I)
        if (DLLs[I].Module == Module.Value)
          return S_OK;
      auto Length = GetModuleFileNameW(Module.Value, Path, DWORD(PathCapacity));
      if (!Length)
        return detail::nativeFailure("Locate loaded worker dependency");
      if (Length == PathCapacity)
        return detail::imageFailure("Truncated loaded worker dependency path");
    } else {
      if (GetLastError() != ERROR_MOD_NOT_FOUND)
        return detail::nativeFailure("Resolve loaded worker dependency");
      auto Length = GetSystemDirectoryW(Path, DWORD(PathCapacity));
      if (!Length)
        return detail::nativeFailure(
            "Locate worker system dependency directory");
      auto NameBytes = std::strlen(Name);
      if (Length >= PathCapacity || NameBytes >= PathCapacity - Length - 1 ||
          std::strpbrk(Name, "\\/:")) {
        return detail::imageFailure(
            "Invalid unresolved worker dependency name");
      }
      Path[Length++] = L'\\';
      for (SIZE_T I = 0; I <= NameBytes; ++I) {
        auto Character = static_cast<unsigned char>(Name[I]);
        if (Character > 127)
          return detail::imageFailure("Non-ASCII worker dependency name");
        Path[Length + I] = Character;
      }
    }
    detail::CompilerHandle Candidate(
        CleanupCounter,
        CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
    if (Candidate.Value == INVALID_HANDLE_VALUE)
      return detail::nativeFailure("Pin worker dependency against replacement");
    BY_HANDLE_FILE_INFORMATION Identity{};
    if (!GetFileInformationByHandle(Candidate.Value, &Identity))
      return detail::nativeFailure("Identify pinned worker dependency");
    for (unsigned I = 0; I < DLLCount; ++I)
      if (sameFile(Identity, DLLs[I].Identity))
        return S_OK;
    if (DLLCount == DLLs.size())
      return detail::imageFailure("Worker dependency capacity exceeded");
    SIZE_T Bytes = 0, UnusedStack = 0;
    Result = extents(Candidate.Value, Bytes, UnusedStack, true);
    if (Result)
      return Result;
    if (Bytes > std::numeric_limits<SIZE_T>::max() - DLLBytes)
      return detail::imageFailure("Overflowed worker dependency allowance");
    auto &Entry = DLLs[DLLCount++];
    Entry.File = std::exchange(Candidate.Value, nullptr);
    Entry.Module = std::exchange(Module.Value, nullptr);
    Entry.Identity = Identity;
    Entry.Bytes = Bytes;
    DLLBytes += Bytes;
    return S_OK;
  }

  HRESULT inspectImports(const void *Data, SIZE_T Bytes) {
    auto *Base = static_cast<const unsigned char *>(Data);
    if (Bytes < sizeof(IMAGE_NT_HEADERS64)) {
      return detail::imageFailure("Truncated inspected dependency image");
    }
    auto *DOS = reinterpret_cast<const IMAGE_DOS_HEADER *>(Base);
    if (DOS->e_magic != IMAGE_DOS_SIGNATURE || DOS->e_lfanew < 0 ||
        SIZE_T(DOS->e_lfanew) > Bytes - sizeof(IMAGE_NT_HEADERS64)) {
      return detail::imageFailure("Invalid inspected dependency DOS header");
    }
    auto *NT =
        reinterpret_cast<const IMAGE_NT_HEADERS64 *>(Base + DOS->e_lfanew);
    if (NT->Signature != IMAGE_NT_SIGNATURE ||
        NT->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
      return detail::imageFailure("Invalid inspected dependency image header");
    }
    const auto &Directory =
        NT->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!Directory.VirtualAddress && !Directory.Size)
      return S_OK;
    if (!Directory.VirtualAddress || Directory.VirtualAddress > Bytes ||
        Directory.Size > Bytes - Directory.VirtualAddress) {
      return detail::imageFailure("Invalid inspected dependency import span");
    }
    auto *Rows = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(
        Base + Directory.VirtualAddress);
    for (SIZE_T I = 0; I < Directory.Size / sizeof(*Rows); ++I) {
      if (!Rows[I].Name)
        return S_OK;
      if (Rows[I].Name >= Bytes ||
          !std::memchr(Base + Rows[I].Name, 0, Bytes - Rows[I].Name)) {
        return detail::imageFailure("Invalid inspected dependency import name");
      }
      auto Result =
          addDependency(reinterpret_cast<const char *>(Base + Rows[I].Name));
      if (Result)
        return Result;
    }
    return detail::imageFailure(
        "Unterminated inspected dependency import directory");
  }

  static HRESULT inspectionRange(SIZE_T Bytes,
                                 MEM_ADDRESS_REQUIREMENTS &Bounds) {
    if (!Bytes)
      return detail::imageFailure("Empty worker inspection extent");
    SYSTEM_INFO System{};
    GetSystemInfo(&System);
    auto Maximum =
        reinterpret_cast<ULONG_PTR>(System.lpMaximumApplicationAddress);
    auto Alignment = SIZE_T(System.dwAllocationGranularity);
    // Native hybrid images need a 64-bit inspection address, not low VA space.
    ULONG_PTR Address = 0x100000000ull;
    while (Address < Maximum) {
      MEMORY_BASIC_INFORMATION Memory{};
      if (VirtualQuery(reinterpret_cast<void *>(Address), &Memory,
                       sizeof(Memory)) != sizeof(Memory))
        return detail::nativeFailure("Find bounded inspection address range");
      auto Base = reinterpret_cast<ULONG_PTR>(Memory.BaseAddress);
      auto Candidate = std::max(Base, Address);
      auto Aligned = (Candidate + Alignment - 1) / Alignment * Alignment;
      if (Memory.State == MEM_FREE && Aligned <= Maximum &&
          Bytes - 1 <= Maximum - Aligned && Aligned >= Base &&
          Aligned - Base <= Memory.RegionSize &&
          Bytes <= Memory.RegionSize - (Aligned - Base)) {
        Bounds.LowestStartingAddress = reinterpret_cast<void *>(Aligned);
        Bounds.HighestEndingAddress =
            reinterpret_cast<void *>(Aligned + Bytes - 1);
        return S_OK;
      }
      if (!Memory.RegionSize || Memory.RegionSize > Maximum - Base)
        break;
      Address = Base + Memory.RegionSize;
    }
    std::fputs("No bounded inspection address range available\n", stderr);
    return HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY);
  }

  HRESULT inspectFile(HANDLE File, SIZE_T &Bytes) {
    feme::warp::CompilerMemoryLease MappingCharge;
    auto Result = ChargeExtents ? MappingCharge.reserve(&Memory, Bytes) : S_OK;
    if (Result) {
      std::fputs("FeMe WARP compiler: worker inspection admission failed\n",
                 stderr);
      return Result;
    }
    HANDLE Mapping = CreateFileMappingW(
        File, nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr);
    if (!Mapping)
      return detail::nativeFailure("Create admitted worker inspection mapping");
    void *Data = nullptr;
    MEM_ADDRESS_REQUIREMENTS Bounds{};
    for (;;) {
      Bounds = {};
      Result = inspectionRange(Bytes, Bounds);
      if (Result)
        break;
      MEM_EXTENDED_PARAMETER Parameter{};
      Parameter.Type = MemExtendedParameterAddressRequirements;
      Parameter.Pointer = &Bounds;
      Data = MapViewOfFile3(Mapping, GetCurrentProcess(), nullptr, 0, 0, 0,
                            PAGE_READONLY, &Parameter, 1);
      if (Data)
        break;
      auto Code = GetLastError();
      if (Code != ERROR_NOT_ENOUGH_MEMORY) {
        Result = detail::nativeFailure("Map admitted worker inspection image");
        break;
      }
      std::fprintf(stderr,
                   "Bounded worker inspection capacity=%zu native-error=%lu; "
                   "growing by one allocation unit\n",
                   Bytes, Code);
      SYSTEM_INFO System{};
      GetSystemInfo(&System);
      auto Extra = SIZE_T(System.dwAllocationGranularity);
      if (!Extra || Extra > std::numeric_limits<SIZE_T>::max() - Bytes) {
        std::fputs("Overflowed worker inspection extent\n", stderr);
        Result = E_OUTOFMEMORY;
        break;
      }
      if (ChargeExtents) {
        feme::warp::CompilerMemoryLease Extension;
        Result = Extension.reserve(&Memory, Extra);
        if (Result)
          break;
        Result = Extension.transferTo(MappingCharge, Extra, Transfer);
        if (Result)
          break;
      }
      Bytes += Extra;
    }
    SIZE_T Actual = 0;
    auto Address = reinterpret_cast<ULONG_PTR>(Data);
    auto Lower = reinterpret_cast<ULONG_PTR>(Bounds.LowestStartingAddress);
    auto Upper = reinterpret_cast<ULONG_PTR>(Bounds.HighestEndingAddress);
    if (!Result)
      Result = detail::reservationBytes(GetCurrentProcess(), Data, Actual);
    if (!Result && (Actual > Bytes || Address < Lower || Address > Upper ||
                    !Actual || Actual - 1 > Upper - Address))
      Result = detail::imageFailure(
          "Inspection mapping exceeded enforced address bounds");
    if (!Result)
      Result = inspectImports(Data, Actual);
    bool Retired = true;
    if (Data && !UnmapViewOfFile(Data)) {
      auto Failure =
          detail::nativeFailure("Unmap admitted worker inspection image");
      if (!Result)
        Result = Failure;
      if (CleanupCounter)
        ++*CleanupCounter;
      Retired = false;
    }
    if (!CloseHandle(Mapping)) {
      auto Failure =
          detail::nativeFailure("Close admitted worker inspection mapping");
      if (!Result)
        Result = Failure;
      if (CleanupCounter)
        ++*CleanupCounter;
      Retired = false;
    }
    if (!Retired)
      MappingCharge.retainLeakedBacking();
    return Result;
  }

  HRESULT inspectDependencies() {
    auto Result = inspectFile(File, ImageBytes);
    if (Result)
      return Result;
    for (unsigned I = 0; I < DLLCount; ++I) {
      auto Previous = DLLs[I].Bytes;
      Result = inspectFile(DLLs[I].File, DLLs[I].Bytes);
      if (Result)
        return Result;
      auto Growth = DLLs[I].Bytes - Previous;
      if (Growth > std::numeric_limits<SIZE_T>::max() - DLLBytes) {
        return detail::imageFailure(
            "Overflowed native worker dependency allowance");
      }
      DLLBytes += Growth;
    }
    return S_OK;
  }

  SIZE_T bytes() const { return ImageBytes + StackBytes + DLLBytes; }

  HRESULT initialize(const wchar_t *Path) {
    if (File != INVALID_HANDLE_VALUE) {
      std::fputs("Worker image already pinned\n", stderr);
      return E_INVALIDARG;
    }
    CompilerStartupImage Next(Memory, Transfer, CleanupCounter);
    Next.ChargeExtents = ChargeExtents;
    Next.File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (Next.File == INVALID_HANDLE_VALUE)
      return detail::nativeFailure("Pin worker image against replacement");
    // Windows compatibility handling can add this image without a PE import.
    // Admit its measured closure even when the current child does not load it.
    auto Result = Next.addDependency("apphelp.dll");
    // The Windows crypto provider can appear only after compilation begins.
    if (!Result)
      Result = Next.addDependency("bcryptPrimitives.dll");
    if (!Result)
      Result = extents(Next.File, Next.ImageBytes, Next.StackBytes);
    if (!Result)
      Result = Next.inspectDependencies();
    if (Result)
      return Result;
    if (Next.ImageBytes >
            std::numeric_limits<SIZE_T>::max() - Next.StackBytes ||
        Next.DLLBytes > std::numeric_limits<SIZE_T>::max() - Next.ImageBytes -
                            Next.StackBytes) {
      return detail::imageFailure("Overflowed worker startup allowance");
    }
    Result = Next.ChargeExtents
                 ? Next.Charge.reserve(&Next.Memory, Next.bytes())
                 : S_OK;
    if (Result) {
      std::fputs("FeMe WARP compiler: worker startup image admission failed\n",
                 stderr);
      return Result;
    }
    Charge.swap(Next.Charge);
    std::swap(File, Next.File);
    std::swap(ImageBytes, Next.ImageBytes);
    std::swap(StackBytes, Next.StackBytes);
    std::swap(DLLBytes, Next.DLLBytes);
    std::swap(DLLCount, Next.DLLCount);
    std::swap(DLLs, Next.DLLs);
    return S_OK;
  }
};

} // namespace feme::warp

#endif
