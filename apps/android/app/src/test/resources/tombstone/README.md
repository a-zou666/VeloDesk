These are constructed fixtures, not evidence of a crash on a real device.

`tombstone.proto` was downloaded on 2026-11-16 from AOSP's GitHub mirror:
https://raw.githubusercontent.com/aosp-mirror/platform_system_core/master/debuggerd/proto/tombstone.proto

SHA256: `4bc64faf6b96c1f25a7b288802392f84872c948b39cd1a28f223ade68cf02af4`

`generate-fixtures.py` uses Google's protobuf runtime and an independently declared subset of that schema to construct `sample-segv.pb` and `sample-abort.pb`. No ad-hoc protobuf encoder is used for these fixtures. The Kotlin parser tests check the correct crash-thread map entry, 30-frame limit, unsigned 64-bit fault address, negative `int32` signal code, abort message and ignored fields. Additional wire-level tests check truncated/malformed fields and all unknown wire types.

The consumed AOSP field numbers are Tombstone pid=5, tid=6, signal_info=10, abort_message=14, threads=16; Thread id=1, name=2, current_backtrace=4; BacktraceFrame rel_pc=1, function_name=4, function_offset=5, file_name=6; Signal number=1, name=2, code=3, code_name=4, has_fault_address=8, fault_address=9.
