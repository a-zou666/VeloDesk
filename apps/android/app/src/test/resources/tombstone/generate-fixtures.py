"""Construct AOSP-compatible fixtures using Google's protobuf runtime (no custom wire encoder).

The descriptor includes the consumed fields of the adjacent AOSP tombstone.proto.
Extra fields are intentionally omitted; the resulting messages remain valid AOSP protobufs.
"""
from pathlib import Path
from google.protobuf import descriptor_pb2, descriptor_pool, message_factory

root = Path(__file__).resolve().parent
proto = descriptor_pb2.FileDescriptorProto(name="tombstone-fixture.proto", package="fixture", syntax="proto3")
F = descriptor_pb2.FieldDescriptorProto

def message(name):
    return proto.message_type.add(name=name)

def field(msg, name, number, kind, type_name=None, repeated=False):
    f = msg.field.add(name=name, number=number, type=kind,
                      label=F.LABEL_REPEATED if repeated else F.LABEL_OPTIONAL)
    if type_name:
        f.type_name = ".fixture." + type_name

signal = message("Signal")
for name, number, kind in [("number", 1, F.TYPE_INT32), ("name", 2, F.TYPE_STRING),
                            ("code", 3, F.TYPE_INT32), ("code_name", 4, F.TYPE_STRING),
                            ("has_sender", 5, F.TYPE_BOOL), ("sender_uid", 6, F.TYPE_INT32),
                            ("sender_pid", 7, F.TYPE_INT32), ("has_fault_address", 8, F.TYPE_BOOL),
                            ("fault_address", 9, F.TYPE_UINT64)]:
    field(signal, name, number, kind)
frame = message("BacktraceFrame")
for name, number, kind in [("rel_pc", 1, F.TYPE_UINT64), ("pc", 2, F.TYPE_UINT64), ("sp", 3, F.TYPE_UINT64),
                            ("function_name", 4, F.TYPE_STRING), ("function_offset", 5, F.TYPE_UINT64),
                            ("file_name", 6, F.TYPE_STRING), ("file_map_offset", 7, F.TYPE_UINT64),
                            ("build_id", 8, F.TYPE_STRING)]:
    field(frame, name, number, kind)
thread = message("Thread")
field(thread, "id", 1, F.TYPE_INT32)
field(thread, "name", 2, F.TYPE_STRING)
field(thread, "current_backtrace", 4, F.TYPE_MESSAGE, "BacktraceFrame", repeated=True)
tombstone = message("Tombstone")
field(tombstone, "build_fingerprint", 2, F.TYPE_STRING)
field(tombstone, "pid", 5, F.TYPE_UINT32)
field(tombstone, "tid", 6, F.TYPE_UINT32)
field(tombstone, "signal_info", 10, F.TYPE_MESSAGE, "Signal")
field(tombstone, "abort_message", 14, F.TYPE_STRING)
entry = tombstone.nested_type.add(name="ThreadsEntry")
entry.options.map_entry = True
field(entry, "key", 1, F.TYPE_UINT32)
field(entry, "value", 2, F.TYPE_MESSAGE, "Thread")
field(tombstone, "threads", 16, F.TYPE_MESSAGE, "Tombstone.ThreadsEntry", repeated=True)

pool = descriptor_pool.DescriptorPool()
pool.Add(proto)
Tombstone = message_factory.GetMessageClass(pool.FindMessageTypeByName("fixture.Tombstone"))

sample = Tombstone(pid=4321, tid=4322, build_fingerprint="fixture/constructed/AOSP-compatible")
sample.signal_info.number = 11
sample.signal_info.name = "SIGSEGV"
sample.signal_info.code = 1
sample.signal_info.code_name = "SEGV_MAPERR"
sample.signal_info.has_fault_address = True
sample.signal_info.fault_address = 0xFFFFABCD12345678
sample.threads[4321].id = 4321
sample.threads[4321].name = "main"
sample.threads[4321].current_backtrace.add(rel_pc=0xDEAD, file_name="libunrelated.so", function_name="wrongThread")
crash = sample.threads[4322]
crash.id = 4322
crash.name = "signaling_thread"
for index in range(35):
    crash.current_backtrace.add(
        rel_pc=0x12000 + index * 0x20, pc=0x7A00012000 + index * 0x20, sp=0x7FF001000,
        file_name="/data/app/dev.rdpplus.client/lib/arm64/libjingle_peerconnection_so.so",
        function_name="webrtc::PeerConnection::Close" if index == 0 else f"fixture::Frame{index}",
        function_offset=index, build_id="fixture-build-id")
(root / "sample-segv.pb").write_bytes(sample.SerializeToString(deterministic=True))

abort = Tombstone(pid=4321, tid=4322, abort_message="CHECK failed: receiver != nullptr")
abort.signal_info.number = 6
abort.signal_info.name = "SIGABRT"
abort.signal_info.code = -6
abort.signal_info.code_name = "SI_TKILL"
abort.signal_info.has_sender = True
abort.signal_info.sender_uid = 10322
abort.signal_info.sender_pid = 4321
abort.threads[4322].CopyFrom(crash)
(root / "sample-abort.pb").write_bytes(abort.SerializeToString(deterministic=True))
print("Generated sample-segv.pb and sample-abort.pb with google.protobuf")
