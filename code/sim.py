# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///

from ctypes import CDLL, c_int, c_size_t, c_uint64, c_void_p
from pathlib import Path

lib = CDLL(str(Path(__file__).resolve().with_name("libiommu.dylib")))

lib.align_down_4k.argtypes = [c_uint64]
lib.align_down_4k.restype = c_uint64

lib.iommu_create.argtypes = [c_size_t, c_int]
lib.iommu_create.restype = c_void_p

lib.iommu_destroy.argtypes = [c_void_p]
lib.iommu_destroy.restype = None

lib.iommu_domain_alloc.argtypes = [c_void_p]
lib.iommu_domain_alloc.restype = c_int

lib.iommu_map.argtypes = [c_void_p, c_int, c_uint64, c_uint64, c_size_t]
lib.iommu_map.restype = c_int

lib.iommu_unmap.argtypes = [c_void_p, c_int, c_uint64, c_size_t]
lib.iommu_unmap.restype = c_size_t


def check_indexing(page_size, levels, cases):
    print(f"{page_size // 1024} KiB pages, {levels} levels", flush=True)
    iommu = lib.iommu_create(page_size, levels)
    if iommu is None:
        raise RuntimeError("Could not create IOMMU object")

    try:
        domain = lib.iommu_domain_alloc(iommu)
        if domain < 0:
            raise RuntimeError("Could not allocate IOMMU domain")

        for iova, expected_root in cases:
            print(f"  IOVA {iova:#x}, expected root slot {expected_root}", flush=True)
            status = lib.iommu_map(iommu, domain, iova, iova, page_size)
            if status != 0:
                raise RuntimeError(f"map failed for IOVA {iova:#x}: {status}")
        lib.iommu_unmap(iommu, domain, cases[0][0], page_size)
    finally:
        lib.iommu_destroy(iommu)


if __name__ == "__main__":
    check_indexing(4096, 3, [
        (0x1000, 0),
        (0x1F_F000, 0),  # Last page before the middle index changes.
        (0x20_0000, 0),
        (0x3FFF_F000, 0),  # Last page before the root index changes.
        (0x4000_0000, 1),
        (0x4040_3000, 1),  # Slots 1, 2, 3.
        (0x7F_FFFF_F000, 511),
    ])
    check_indexing(16384, 3, [
        (0x4000, 0),
        (0xF_FFFF_C000, 0),
        (0x10_0000_0000, 1),
        (0x10_0400_C000, 1),  # Slots 1, 2, 3.
        (0x7FFF_FFFF_C000, 2047),
    ])
    check_indexing(4096, 4, [
        (0x4000_0000, 0),  # This address uses root slot 1 with three levels.
        (0x7F_FFFF_F000, 0),
        (0x80_0000_0000, 1),
        (0xFFFF_FFFF_F000, 511),
    ])
