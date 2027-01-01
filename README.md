# Filesystem-exFAT

## Offline engineering handbook

The [exFAT handbook](docs/exFAT.pdf) explores **Allocation without a mandatory chain**. Its 38 pages include a worked image, annotated source, field tables, I/O traces, recovery exercises and a linked index.

The lab pins the provider source at [c6cca23f7765](https://github.com/Infiltrator-Projects/Filesystem-exFAT/tree/c6cca23f7765fdbd6d5ed040ea4ec6fd454876d6). It exercises the stated geometry. The project’s qualification limits still apply.

Save the original PDF and extract the attached `workshop.zip`. With the Linux development tools listed in the lab, run these commands from the checkout root using a fresh study directory.

```sh
mkdir study
pdfdetach -save 1 -o study/workshop.zip docs/exFAT.pdf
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
- Qualification must include original-system interoperability on genuine hardware or an authentic original OS running in emulation/virtualisation, including both media origins, native limits and variants, and applicable native recovery/maintenance. Record OS/version, geometry, exact source revision, operations, evidence and limitations. Modern-tool exchange, internal tests, packaging, and publication are separate evidence; none alone establishes original-system parity. Never weaken tests or report unsupported operations as successful.
- Treat any discovered incompatibility as a defect, even after a stable release. Keep implementation completion, original-system interoperability and release status distinct; explicitly record unverified scope and do not claim full compatibility before it is demonstrated.


## 1. Purpose and format scope

Microsoft exFAT; embedded format-selected ChaN FatFs engine. This repository owns the format-specific implementation of `exFAT.so` for InfiltratorOS.

## 2. On-disk architecture and invariants

Boot regions, allocation bitmap, FAT and directory entry sets jointly identify allocation. Distinguish contiguous NoFatChain streams from FAT-linked chains, validate entry-set and name metadata, and use host logical sector geometry during formatting.

## 3. Common V2 implementation and capabilities

The hosted native Common V2 descriptor exposes CORE namespace and file operations, including create, write, remove, rename and truncate; VOLUME query, sync, format, label retrieval/update, check and repair; ALLOCATION and DEFRAG map/plan/execute/verify/recover; and the default format profile. The freestanding read-only profile omits hosted mutation. Native read faults are preserved across namespace operations. Actual media-specific restrictions and exact-package qualification govern use. The canonical entry point is `infiltrator_filesystem_api_v2`. Consumers must negotiate the actual profile and operation masks and use bounded, partition-relative host I/O. A source-level callback does not by itself establish that every format variant or host profile is qualified.

## 4. Integrity, mutation, allocation and recovery

Exclusive durable host I/O is required for writing. Ordinary namespace mutations and whole-file relocation publish the native exFAT VolumeDirty flag to both boot copies, order data before allocation and entry-set publication, and clear the flag only after durable completion. Relocation walks nested native directories, handles both FAT-chained and NoFatChain streams, and does not reserve private journal sectors. Interrupted native relocation is recovered by reconstructing allocation ownership from the complete reachable namespace before the dirty flag is cleared. The legacy tagged redo reader remains solely for backward recovery of media created by older releases. Hosted and freestanding qualification are separate; do not infer production BOOT acceptance from hosted implementation completion. Never silently substitute a kernel or FUSE driver or treat a rejected or unavailable operation as success.

## 5. Build, installation and release

The target installation is `/System/Libraries/Filesystems/exFAT.so` and `/System/Resources/Manuals/Filesystems/exFAT.pdf`. The project release policy is a portable amd64 DEB and a CPU-native source-first RUN, with GitHub's automatic source archive; do not treat this policy statement as verification of the current installer payload. The release workflow is the authoritative executable build and package specification. Historical adapters and test artifacts are not additional production filesystem authorities.

## 6. Qualification and limitations

[Recorded qualification workflow](https://github.com/Infiltrator-Projects/Filesystem-exFAT/actions/runs/45526922601) · [Current workflows](https://github.com/Infiltrator-Projects/Filesystem-exFAT/actions?query=branch%3Amain). A successful workflow establishes the tested scope only, not complete original-format parity, physical-media crash safety, or production BOOT/kernel integration. Use disposable images for destructive qualification.

## 7. Technical references and provenance

- [Provider implementation](module/exfat_common.c)
- [Native design or source provenance](native/filesystems/exfat/DESIGN.md)
- [Migration and source history](docs/RELEASE_SCOPE.md)
- [Earlier compact edition drawing source](docs/exFAT.pdfstreams) and [PDF](docs/exFAT.pdf)
- [Project philosophy](docs/PHILOSOPHY.md)
- [Common ABI](https://github.com/Infiltrator-Projects/Libraries)

The original-format reference and historical migration notes describe different evidence from the current production provider. When descriptions disagree, the current exported descriptor, implementation, executable tests and exact-revision release evidence take precedence.

The [engineering reference](docs/exFAT-TECHNICAL-REFERENCE.md) is the unified technical manual; worked examples are integrated into the appropriate chapters.

Hosted, firmware and external test builds use the upstream Common V2 header. The source archive and native installer resolve the same immutable Libraries revision as the Git checkout.
