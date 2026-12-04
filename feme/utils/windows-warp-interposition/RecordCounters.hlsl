// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

struct Record {
  uint tag;
  uint2 coordinates;
  float weight;
#if RECORD_WORDS > 4
  uint4 padding[(RECORD_WORDS - 4) / 4];
#endif
};
#if INDEXED_RECORDS
#ifdef CONSUME
#define SELECTED_INDEX ((id.x & 1) ^ 1)
#else
#define SELECTED_INDEX (id.x & 1)
#endif
#define SELECTED_RECORDS records[NonUniformResourceIndex(SELECTED_INDEX)]
#else
#define SELECTED_RECORDS records
#endif
#if BOUNDED_RECORDS
RWStructuredBuffer<Record> records[2] : register(u0);
RWByteAddressBuffer output : register(u2);
#define LOAD_RECORD(view) view[counterIndex = view.DecrementCounter()]
#define STORE_RECORD(view, value)                                              \
  view[counterIndex = view.IncrementCounter()] = value
#else
#ifdef CONSUME
#if INDEXED_RECORDS
ConsumeStructuredBuffer<Record> records[2] : register(u0);
RWByteAddressBuffer output : register(u2);
#else
ConsumeStructuredBuffer<Record> records : register(u0);
RWByteAddressBuffer output : register(u1);
#endif
#else
#if INDEXED_RECORDS
AppendStructuredBuffer<Record> records[2] : register(u0);
#else
AppendStructuredBuffer<Record> records : register(u0);
#endif
#endif
#define LOAD_RECORD(view) view.Consume()
#define STORE_RECORD(view, value) view.Append(value)
#endif

[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
#if BOUNDED_RECORDS
  uint counterIndex;
#endif
#ifdef CONSUME
#if INDEXED_RECORDS && BRANCH_COUNTER_SELECTION
  Record p;
  [branch] if (id.x & 1) p = LOAD_RECORD(records[0]);
  else p = LOAD_RECORD(records[1]);
#else
  Record p = LOAD_RECORD(SELECTED_RECORDS);
#endif
  uint base = 4 * RECORD_WORDS * (2 + id.x);
  output.Store4(base, uint4(p.tag, p.coordinates, asuint(p.weight)));
#if RECORD_WORDS > 4
  [unroll] for (uint i = 0; i < (RECORD_WORDS - 4) / 4; ++i)
      output.Store4(base + 16 + i * 16, p.padding[i]);
#endif
#else
  Record p;
  p.tag = id.x;
  p.coordinates = uint2(0x80000000u | id.x, 0xf0000000u + 17 * id.x);
  p.weight = float(id.x) + 0.25;
#if RECORD_WORDS > 4
  [unroll] for (uint i = 0; i < (RECORD_WORDS - 4) / 4; ++i) p.padding[i] =
      0xa0000000u | (id.x * 257 + (uint4(0, 1, 2, 3) + 4 + i * 4) * 17);
#endif
#if INDEXED_RECORDS && BRANCH_COUNTER_SELECTION
  [branch] if (id.x & 1) STORE_RECORD(records[1], p);
  else STORE_RECORD(records[0], p);
#else
  STORE_RECORD(SELECTED_RECORDS, p);
#endif
#endif
#if BOUNDED_RECORDS
  uint ticketOffset = 20 * RECORD_WORDS * 4 + id.x * 4;
#ifdef CONSUME
  ticketOffset += 64;
#endif
  output.Store(ticketOffset, counterIndex);
#endif
}
