# Artifact and cache wire formats

All integer fields below use little-endian byte encoding. Readers check counts, exact record length and versions before installing anything. A craft64 domain-separated identity uses SHA-256 over the NUL-terminated project name, LE32 domain length, domain bytes, LE32 version, LE64 payload length and payload bytes. [Identity implementation](../../src/core/base/sha256.c)

## Relocatable block

A `C64ART` record (zero-padded eight-byte magic) has schema 3, native ABI 8, a 204-byte fixed header, variable arrays and a 32-byte trailer. Total length is bounded by 65,536 bytes. The fields below give offsets from the start of the header. [Encoder and decoder](../../src/compile/artifact/codec.c) / [Limits](../../src/compile/artifact/artifact.h)

| Offsets | Width | Meaning |
| --- | --- | --- |
| 0 | 8 | Magic |
| 8, 12, 16, 20 | 4 each | Schema, native ABI, exact-counter mode, guest word count |
| 24, 28, 32, 36 | 4 each | Host word count, relocation count, deopt count, flags |
| 40, 48, 56 | 8 each | Guest entry PC, mapping epoch, source generation |
| 64, 96, 128 | 32 each | Image digest, profile digest, block identity |
| 160 | 32 | Guest-to-host resident register map |
| 192, 196, 200 | 4 each | Direct-link count, deferred-edge bits, Boolean entry flag kill |

The body contains, in order, up to 192 guest words, 8,192 RV64 words, 512 relocation triples of 12 bytes, 576 deopt records of 40 bytes and 16 link records of 20 bytes. The trailer hashes the preceding bytes in the `relocatable.artifact` domain. The block identity independently binds PC, source, profile, image, epochs, ABI and compilation modes. A relocation carries the instruction offset, target offset and kind. The installer checks the instruction shape and representable displacement. Deopts describe a frontier and resume action. Links name the full guest target and aligned code sites. [Key construction](../../src/compile/artifact/keys.c) / [Structural validation](../../src/compile/artifact/validate.c)

## Disk containers

| File | Header and lookup |
| --- | --- |
| `.c64pack` | `C64PACK1`, version 3. An 80-byte header holds payload size, 32-byte normalized request ID and 32-byte keyed tag. A single encoded artifact follows. |
| `.c64aot` | `C64AOT01`, version 4. An 80-byte header holds count, plan digest and index digest. A sorted 48-byte entry per PC carries LE64 PC, LE32 offset, LE32 size and a 32-byte member digest. Encoded members follow contiguously. |

Pack lookup normalizes the image and live generations for content reuse. It validates the complete frozen request or an allowed deterministic capacity-retry prefix, then rebinds the matching record to the new live key. A bundle has at most 4,096 members and 64 MiB. Index validation checks order, bounds, contiguous offsets and exact end of file. A binary search locates a member. Its digest, payload and source are checked when needed. A bad digest or malformed member disables that entry in the executor's view and evicts the matching disk inode if present. Other members remain usable. A request with a different source or mode leaves the member available for later matches. [Pack reader](../../src/compile/cache/pack.c) / [Bundle reader](../../src/compile/cache/bundle.c)

Earlier disk containers can contain a signed word load folded across a guest instruction boundary. The current readers reject those container versions and rebuild on demand. The artifact schema and the native calling convention are unchanged.

The [shared translation cache](../../src/compile/cache/shm.c) uses a separate version 4 format. An entry carries the 32-byte resident register map needed for fault recovery. The reader checks its register assignments before installation. The cache fingerprint includes the format version, layout sizes, executable identity and host capabilities.

The store requires a mode-0700 directory owned by the effective UID. It uses a private key for pack tags and separate bundle authentication data so reproducible bundle bytes can be identical across directories. Regular-file, owner, permissions and link-count checks constrain reads. A rename publishes complete files and the budget accounts for allocated disk blocks. A digest describes contents. Source compatibility, ownership and publication checks are also required before executing a record. [Storage](../../src/compile/cache/storage.c) / [Corruption and rebuilding tests](../../tests/integration/aot.sh)
