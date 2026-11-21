import ctypes as C
import pathlib
import sys


class Ahe(C.Structure):
    _fields_ = [("abi", C.c_uint32), ("size", C.c_uint32)] + [
        (name, C.c_void_p)
        for name in ("user", "create", "submit", "sync", "destroy", "alloc", "free")
    ]


class CopyRange(C.Structure):
    _fields_ = [
        ("src", C.c_void_p),
        ("alias", C.c_void_p),
        ("dst", C.c_uint64),
        ("size", C.c_uint64),
    ]


def ahe_smoke(directory):
    lib = C.CDLL(str(directory / "libmooncake_ahe.so.1"))
    ext = Ahe(1, C.sizeof(Ahe))
    lib.mooncake_ahe_extension_get.argtypes = [C.POINTER(Ahe)]
    assert lib.mooncake_ahe_extension_get(C.byref(ext)) == 0
    create = C.CFUNCTYPE(C.c_void_p, C.c_void_p, C.c_int, C.c_uint32)(ext.create)
    submit = C.CFUNCTYPE(
        C.c_int, C.c_void_p, C.c_void_p, C.POINTER(CopyRange), C.c_size_t, C.c_uint32
    )(ext.submit)
    sync = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_void_p)(ext.sync)
    destroy = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p)(ext.destroy)
    alloc = C.CFUNCTYPE(
        C.c_int,
        C.c_void_p,
        C.c_int,
        C.c_uint64,
        C.POINTER(C.c_void_p),
        C.POINTER(C.c_void_p),
    )(ext.alloc)
    free = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p)(ext.free)
    hip = C.CDLL("libgalaxyhip.so.5")
    hip.hipMalloc.argtypes = [C.POINTER(C.c_void_p), C.c_size_t]
    hip.hipMemcpy.argtypes = [C.c_void_p, C.c_void_p, C.c_size_t, C.c_int]
    hip.hipFree.argtypes = [C.c_void_p]
    hip.hipModuleLoad.argtypes = [C.POINTER(C.c_void_p), C.c_char_p]
    hip.hipModuleGetFunction.argtypes = [C.POINTER(C.c_void_p), C.c_void_p, C.c_char_p]
    hip.hipModuleUnload.argtypes = [C.c_void_p]
    module = C.c_void_p()
    assert (
        hip.hipModuleLoad(
            C.byref(module), str(directory / "mc_copy_kernel.co").encode()
        )
        == 0
    )
    for name in (b"MCStoreH2DScatterKernel", b"MCStoreH2DGroupedKernel"):
        function = C.c_void_p()
        assert hip.hipModuleGetFunction(C.byref(function), module, name) == 0
        print(f"GPU kernel entry {name.decode()}: PASS", flush=True)
    assert hip.hipModuleUnload(module) == 0
    handle = create(None, 0, 2)
    assert handle, "AHE create failed"
    cases = 0
    try:
        for count, size, src_offset, dst_offset in [
            (1, 4096, 0, 0),
            (31, 16384, 0, 0),
            (32, 16384, 0, 0),
            (33, 32768, 0, 0),
            (128, 16384, 0, 0),
            (129, 32768, 0, 0),
            (257, 65536, 0, 0),
            (1025, 16384, 0, 0),
            (33, 16385, 1, 1),
            (128, 32769, 3, 1),
            (257, 65533, 7, 3),
        ]:
            total = count * size
            host, alias, device = C.c_void_p(), C.c_void_p(), C.c_void_p()
            assert (
                alloc(None, 0, total + src_offset, C.byref(host), C.byref(alias)) == 0
            )
            assert hip.hipMalloc(C.byref(device), total + dst_offset) == 0
            out = C.create_string_buffer(total)
            try:
                for repeat in range(3):
                    value = (count + repeat * 31) % 256
                    expected = bytearray()
                    for i in range(count):
                        byte = (value + i * 17) % 256
                        C.memset(host.value + src_offset + i * size, byte, size)
                        expected.extend(bytes([byte]) * size)
                    ranges = (CopyRange * count)(
                        *[
                            CopyRange(
                                host.value + src_offset + i * size,
                                alias.value + src_offset + i * size,
                                device.value + dst_offset + i * size,
                                size,
                            )
                            for i in range(count)
                        ]
                    )
                    assert submit(None, handle, ranges, count, repeat % 2) == 0
                    assert sync(None, handle) == 0
                    assert hip.hipMemcpy(out, device.value + dst_offset, total, 2) == 0
                    assert out.raw == expected, (count, size, repeat)
                    cases += 1
                # A missing mapped alias must stay on the per-range DMA path.
                for item in ranges:
                    item.alias = None
                assert submit(None, handle, ranges, count, 0) == 0
                assert sync(None, handle) == 0
                assert hip.hipMemcpy(out, device.value + dst_offset, total, 2) == 0
                assert out.raw == expected
                cases += 1
            finally:
                assert hip.hipFree(device) == 0
                free(None, host)
            print(f"AHE count={count} size={size}: scatter/reuse/DMA PASS", flush=True)
        assert submit(None, handle, None, 0, 0) == 0
        assert submit(None, handle, None, 1, 0) != 0
    finally:
        destroy(None, handle)
    print(f"AHE PASS: {cases} byte-exact copies + invalid/empty input", flush=True)


if __name__ == "__main__":
    ahe_smoke(pathlib.Path(sys.argv[1]))
