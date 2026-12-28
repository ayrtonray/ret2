# ret2 input file format

Version 1. All integers are little-endian and two's complement where signed.
There is no padding.

## Header

The file starts with a 32-byte header:

| Offset | Size | Value |
|---|---|---|
| 0 | 8 | `72 65 74 32 69 6e 70 00` (`"ret2inp"`, NUL) |
| 8 | 4 | version, 1 |
| 12 | 4 | reserved, 0 |
| 16 | 8 | entry count |
| 24 | 8 | byte offset of the index |

## Payloads and index

Payload bytes immediately follow the header. The index follows the payloads at
the byte offset recorded in the header. The index ends at the exact end of the
file.

The index has 24 bytes per entry, in `seq` order:

| Offset | Size | Value |
|---|---|---|
| 0 | 8 | visibility time `t` |
| 8 | 8 | payload offset from file start |
| 16 | 8 | payload length |

Entry `seq` is at `index_offset + 24 * seq`, so lookup is O(1). Payload bytes
must lie between the header and the index.

## Writer

The writer streams payloads to a temporary file in the destination directory
and spills the index to a second temporary file in the same directory. On
close it appends the index, writes the header, calls `fsync`, and renames the
temporary payload file into place. Times added to one file must not decrease.
On any failure the temporary files are removed and an existing destination is
left untouched.

## Reader limits

Files must not be modified or truncated while mapped. Access may then raise
`SIGBUS`, which the library does not catch. Prefer local storage; network
filesystems can also raise `SIGBUS` on I/O errors. Close a file only after
freeing every replay and fork that uses it. The whole file, including future
data, is readable by the process: this is not isolation.
