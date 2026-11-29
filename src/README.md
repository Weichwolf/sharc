# Production sources

`src/` owns processor execution, architectural state, snapshots, consumer memory
bindings and the native call adapter. `src/jit/` owns code preparation: ISA/VISA
decoding, compute-field normalization, LLVM IR lowering, artifact validation and
standalone native optimization and binding.

Lowering emits SSA IR with declared entries, direct control flow, unit/loop
grants and exact cold prefixes. Installed images execute through a private
pointer/control ABI. Execution does not decode or compile instructions. See
`doc/isa-coverage.md` for validated instruction forms.
