//===- WarpTestImports.h - Executable import probes ---------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_FEME_WARP_COMPILER_WARPTESTIMPORTS_H
#define FEME_TOOLS_FEME_WARP_COMPILER_WARPTESTIMPORTS_H

#include <cstring>

#include <Windows.h>

namespace feme::warp::test {
inline void **findImportSlot(const char *Function) {
  auto *Base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
  auto *DOS = reinterpret_cast<IMAGE_DOS_HEADER *>(Base);
  auto *NT = reinterpret_cast<IMAGE_NT_HEADERS *>(Base + DOS->e_lfanew);
  auto RVA = NT->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]
                 .VirtualAddress;
  if (!RVA)
    return nullptr;
  void **Result = nullptr;
  unsigned Matches = 0;
  for (auto *DLL = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(Base + RVA);
       DLL->Name; ++DLL) {
    if (!DLL->OriginalFirstThunk)
      return nullptr;
    auto *Name =
        reinterpret_cast<IMAGE_THUNK_DATA *>(Base + DLL->OriginalFirstThunk);
    auto *Slot = reinterpret_cast<IMAGE_THUNK_DATA *>(Base + DLL->FirstThunk);
    for (; Name->u1.AddressOfData; ++Name, ++Slot) {
      if (IMAGE_SNAP_BY_ORDINAL(Name->u1.Ordinal))
        continue;
      auto *Entry = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(
          Base + Name->u1.AddressOfData);
      if (std::strcmp(reinterpret_cast<const char *>(Entry->Name), Function))
        continue;
      ++Matches;
      Result = reinterpret_cast<void **>(&Slot->u1.Function);
    }
  }
  return Matches == 1 ? Result : nullptr;
}

inline bool setImportSlot(void **Slot, void *Function) {
  DWORD Old = 0, Ignored = 0;
  if (!VirtualProtect(Slot, sizeof(*Slot), PAGE_READWRITE, &Old))
    return false;
  InterlockedExchangePointer(Slot, Function);
  return VirtualProtect(Slot, sizeof(*Slot), Old, &Ignored) != 0;
}
} // namespace feme::warp::test

#endif
