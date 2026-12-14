// RUN: %clang_cc1 -finclude-default-header -fnative-half-type -triple dxil-pc-shadermodel6.6-library -fsyntax-only -verify -verify-ignore-unexpected=note %s
// RUN: %clang_cc1 -finclude-default-header -fnative-half-type -triple spirv-unknown-vulkan-library -fsyntax-only -verify -verify-ignore-unexpected=note %s

void reject_conversions(float F, half H, int I, bool B, double D,
                        float2 F2, half2 H2, float2x2 M, double2 D2) {
  fma(F, F, F); // expected-error {{no matching function for call to 'fma'}}
  fma(H, H, H); // expected-error {{no matching function for call to 'fma'}}
  fma(I, I, I); // expected-error {{no matching function for call to 'fma'}}
  fma(B, B, B); // expected-error {{no matching function for call to 'fma'}}
  fma(F2, F2, F2); // expected-error {{no matching function for call to 'fma'}}
  fma(H2, H2, H2); // expected-error {{no matching function for call to 'fma'}}
  fma(M, M, M); // expected-error {{no matching function for call to 'fma'}}
  fma(D, F, D); // expected-error {{no matching function for call to 'fma'}}
  fma(D2, D2, H2); // expected-error {{no matching function for call to 'fma'}}
}

double2 vector_splat(double D, double2 V) {
  return fma(D, V, D);
  // expected-warning@-1 {{mismatched vector/scalar lowering for fma is deprecated}}
}

double2x2 matrix_splat(double D, double2x2 M) {
  return fma(M, D, M);
}

void reject_shapes(double2 V, double2x2 M) {
  fma(M, V, M); // expected-error {{no matching function for call to 'fma'}}
}
