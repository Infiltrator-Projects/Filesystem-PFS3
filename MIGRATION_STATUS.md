# PFS3 Common V2 migration status

The production `PFS3.so` links the source-owned native PFS1/PFS2
on-disk codec (`native/filesystems/pfs3/core/pfs3_core.c`), the portable
direct-index reader (`pfs3_reader_v2.c`), and the actual Common V2 adapter.
The historical V1 services and Linux driver remain in the repository for
source provenance/test support only. Neither is linked into the installed
module; no filesystem-specific `.ko` is distributed as a fallback.

## Functional scope confirmed by hosted CI

- Common V2 PROBE, read-only MOUNT/UNMOUNT, VOLUME.QUERY, STAT, LIST
  and READ are implemented, with generation-safe independent mount tokens.
- A real reserved index/anode/block/directory decoder traverses native
  PFS on-disk objects. Disposable images test root and regular-file
  lookup, case-insensitive names, directory enumeration, full and
  unaligned reads, missing paths, corrupted anode/index/extension metadata
  and byte-for-byte read-only source-media nonmutation.
- Unknown mode bits, invalid extension geometry, unfinished postponed
  operations and invalid block pointers are rejected.
- The qualified namespace subset is 512-byte-sector direct-index PFS1/PFS2.
  The existing metadata-only hosted mount for larger logical host sectors
  returns UNSUPPORTED for STAT/LIST/READ. Superindexes, large files, links,
  non-ASCII names and other not-yet-qualified features are not represented
  as successful reads. Allocation totals are recorded, not a full
  independent free-space bitmap verification.

## Offline updates

A writable session requires a durable exclusive Common V2 host and the native PFS1 geometry emitted by the formatter. This profile supports ordinary files in one root directory, up to 32 file heads and 46 additional extent records within one anode block. Directory space can impose a lower limit. The existing direct-index reader also handles other supported read-only media.

Before accepting mutations, the driver checks the root, extension, deletion directories, allocation maps, anode chains and directory ownership. Relocation copies to unclaimed sectors and verifies the bytes. Two disjoint sets of normal PFS metadata slots allow the next tree to reach durable storage before publishing the new root. While the root is switching, the reserved bitmap protects both generations. Recovery validates every reference and reconciles the union bitmap against the active root. Unrecognised geometry and ambiguous allocation fail closed.

The protocol assumes reliable flushes and atomic sector writes. It does not guarantee recovery from a torn physical root sector. PFS2 writes, subdirectory changes, links, active deletion directories, superindexes, large-file layouts and arbitrary third-party PFS1 mutations are outside this writer. Original Amiga hardware and emulator interoperability remain unverified.

## Boot and packaging

The packaged `PFS3.so` is the complete freestanding Common V2 ELF.
The release workflow checks both installers and exchanges disposable
images with Hst Imager. Loader acceptance alone does not qualify an
end-to-end kernel boot, original OS behaviour or hardware crash safety.
