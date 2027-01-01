# Filesystem-PFS3

## Offline engineering handbook

The [Amiga PFS3 handbook](docs/PFS3.pdf) explores **Anodes and reserved blocks**. Its 40 pages include a worked image, annotated source, field tables, I/O traces, recovery exercises and a linked index.

The lab pins the provider source at [907151f682d7](https://github.com/Infiltrator-Projects/Filesystem-PFS3/tree/907151f682d71ecb523726c1495e73bd781ba847). It exercises the stated geometry. The project’s qualification limits still apply.

Save the original PDF and extract the attached `workshop.zip`. With the Linux development tools listed in the lab, run these commands from the checkout root using a fresh study directory.

```sh
mkdir study
pdfdetach -save 1 -o study/workshop.zip docs/PFS3.pdf
cd study
unzip -q workshop.zip
sh run.sh
python3 construct.py empty
python3 construct.py example
cmp example.img specimen.img
```

The Python constructors use the recorded sector placements for this example. The separate compiled exercise calculates the layout through the formatter. Both work on new regular files without network access. See `START.txt` and `ORIGIN` in the attachment for prerequisites and source revisions.

## Mandatory original operating-system compatibility

**Modern implementation; original filesystem behaviour; complete native compatibility.** This is a binding engineering requirement for this provider, not a claim that qualification is already complete.

- The authoritative target is the original on-disk format and the original operating system(s) for each supported historical version and variant. Use original specifications, manuals, reference implementations and observed original-system behaviour; a modern driver or utility is an independent oracle, not a substitute for the original system.
- Media created or modified by the Common V2 provider must be recognised and usable by the original system, and original-system media must be usable by the provider. Verify bidirectional creation, reading, writing, modification, remounting and native checking/repair wherever applicable. For non-file formats, apply the equivalent native lifecycle and semantics.
- Preserve native signatures, structures, allocation rules, metadata, names, limits, feature flags, ordering, recovery semantics and variant boundaries. Implement every applicable original feature; do not invent unsupported features or silently substitute another format. Default to the original-compatible profile; later legitimate native variants must be explicitly selected where necessary.
- Better algorithms, caching, memory management, indexing, allocation and defragmentation are encouraged only when their externally observable behaviour and resulting media remain fully compatible. No private on-disk journals, reserved-field markers, proprietary extensions or modernised format semantics. Do not consume reserved space contrary to original rules.
- The production implementation remains the canonical Common V2 shared object; no kernel VFS/FUSE, external formatter or alternate production engine may substitute for it. External implementations may be used as independent test oracles only.
- Qualification must include original-system interoperability on genuine hardware or an authentic original OS running in emulation/virtualisation, including both media origins, native limits and variants, and applicable native recovery/maintenance. Record OS/version, exact source revision, geometry, operations, evidence and limitations. Modern-tool exchange, internal tests, packaging, and publication are separate evidence; none alone establishes original-system parity. Never weaken tests or report unsupported operations as successful.
- Treat any discovered incompatibility as a defect, even after a stable release. Keep implementation completion, original-system interoperability and release status distinct; explicitly record unverified scope and do not claim full compatibility before it is demonstrated.


> **Provider format boundary.** PFS1 and PFS2 disk-type identifiers within Professional File System 3 remain native modes of this single provider; these labels do not mean separate PFS1/PFS2 historical product implementations. The formatter accepts both disk types. PFS2 uses a PFS1 boot block and a PFS2 root with MODE_LARGEFILE, matching the original PFS3aio formatter. Extended-mode restrictions below remain applicable.

## 1. Purpose and format scope

Amiga Professional File System PFS3, direct-index reader and offline PFS1/PFS2 writer. This repository owns the format-specific implementation of `PFS3.so` for InfiltratorOS.

## 2. On-disk architecture and invariants

Root and directory chains, allocation nodes and native block mappings must be validated before exposing a mount. The reader distinguishes filesystem block geometry from host transfer sizes and validates the complete root directory chain.

## 3. Common V2 implementation and capabilities

Boot and the operating system use one standalone Common V2 ELF. The module exposes `infiltrator_filesystem_api_v2`. Both use the same reader, and Boot supplies a read-only host.

## 4. Integrity, mutation, allocation and recovery

A writable session requires a durable exclusive Common V2 host and the direct-index PFS1 or PFS2 geometry emitted by the formatter. This profile supports up to 32 ordinary files and nested directories in total, sharing 46 additional anodes between file extents and directory continuations. Root and nested directories grow in 1024-byte DB blocks. Four additional DBs per generation cover 32 maximum-length names. Each continuation carries the directory owner, parent and generation stamp. The writer checks every reference and frees the retired chain after a durable root switch. Names are case-insensitive ASCII up to 107 bytes. Allocation can fail earlier if fragmented files exhaust the shared anode block. Creation, cross-directory moves, removal of empty directories and subtree relocation preserve surviving anode numbers. The existing direct-index reader also handles other supported read-only media.

Before accepting mutations, the driver checks the root, extension, deletion directories, allocation maps, anode chains and directory ownership. Relocation copies to unclaimed sectors and verifies the bytes. Two disjoint sets of normal PFS metadata slots allow the next tree to reach durable storage before publishing the new root. While the root is switching, the reserved bitmap protects both generations. Recovery validates every reference and reconciles the union bitmap against the active root. Unrecognised geometry and ambiguous allocation fail closed.

For each directory the driver checks the native DB header, the parent and owner anodes, and the reserved block allocation. A parent cannot be moved into its own subtree. The alternate bank receives each child block before the new root is published. Qualification includes failures on either side of a cross-directory move, rejection of a damaged parent pointer and an independent Hst Imager read of a nested file on PFS1.

The protocol assumes reliable flushes and atomic sector writes. It does not guarantee recovery from a torn physical root sector. Links, active deletion directories, superindexes, files with nonzero high size words and arbitrary third-party media mutations are outside this writer. Original Amiga hardware and emulator interoperability remain unverified.

## 5. Build, installation and release

The target installation is `/System/Libraries/Filesystems/PFS3.so` and `/System/Resources/Manuals/Filesystems/PFS3.pdf`. The project release policy is a portable amd64 DEB and a CPU-native source-first RUN, with GitHub's automatic source archive; do not treat this policy statement as verification of the current installer payload. The release workflow is the authoritative executable build and package specification. Historical adapters and test artifacts are not additional production filesystem authorities.

## 6. Qualification and limitations

[Recorded qualification workflow](https://github.com/Infiltrator-Projects/Filesystem-PFS3/actions/runs/45526904930) · [Current workflows](https://github.com/Infiltrator-Projects/Filesystem-PFS3/actions?query=branch%3Amain). A successful workflow establishes the tested scope only, not complete original-format parity, physical-media crash safety, or production BOOT/kernel integration. Use disposable images for destructive qualification.

## 7. Technical references and provenance

- [Provider implementation](module/pfs3_module.c)
- [Native design or source provenance](native/filesystems/pfs3/DESIGN.md)
- [Migration and source history](MIGRATION_STATUS.md)
- [Earlier compact edition drawing source](docs/PFS3.pdfstreams) and [PDF](docs/PFS3.pdf)
- [Project philosophy](docs/PHILOSOPHY.md)
- [Common ABI](https://github.com/Infiltrator-Projects/Libraries)

The original-format reference and historical migration notes describe different evidence from the current production provider. When descriptions disagree, the current exported descriptor, implementation, executable tests and exact-revision release evidence take precedence.

The [engineering reference](docs/PFS3-TECHNICAL-REFERENCE.md) adds field-level original-format guidance. The PDF and editable reference contain one integrated manual.

The offline writer supports regular-file rename, truncate and removal within the supported update profile. Release qualification exercises these operations on both installed builds with 512-byte and 4096-byte logical sectors.
