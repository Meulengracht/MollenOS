# edid

An EDID is the data in which a monitor lists what it can show. It comes in
blocks of 128 bytes. This library turns the blocks into a list of modes with
their full timing and a few facts about the monitor. Every display driver can
link it. It is stage 2 (mechanisms H2 and H3) of
[the design for monitor modes](../../../docs/display-modes-hotplug-design.md).

It has no hardware code, makes no system calls, allocates nothing and writes no
log. The driver reads the blocks and logs the counters of the result.

## Files

| File | Content |
| --- | --- |
| `include/edid/edid.h` | The interface: the types, the checks of a block, `EdidParse` and `EdidGetFallback`. |
| `edid.c` | Reads the blocks: block 0, CTA-861 extension blocks and their data blocks. |
| `modes.c` | The mode list: timings from the tables, merging, video codes, sorting. |
| `tables.c` | The three tables and the functions that search them. |
| `private.h` | What the three files and the host tests share. |

## How a driver uses it

1. Read block 0 and pass it to `EdidCheckBaseBlock`. It says if the block is
   good and how many blocks to read. On a bad checksum, read the block again.
2. Read the other blocks. `EdidCheckExtensionBlock` finds a damaged one, which
   can be read again too.
3. Allocate an `EdidMonitor_t`. It takes about 8 KiB, and the stack of a job is
   only 16 KiB.
4. Call `EdidParse` with all blocks one after the other. A block that stayed bad
   can stay in the buffer. A CTA block with a wrong checksum is used and counted
   in `DamagedBlocks`, as in Linux. Any other bad block is left out.
5. Leave out the modes that the hardware cannot show. For the Raspberry Pi that
   is `BcmDisplayCheckTiming` of `bcm-display`.
6. Call `EdidGetFallback` when there is no monitor, no good block 0, or no mode
   left after step 5.

## Which modes the list gets

| Part of the EDID | How it becomes a mode |
| --- | --- |
| Detailed timing | It holds all timing values. The first one of block 0 that makes a picture is the preferred mode. Before revision 4 this needs a bit in block 0. |
| Video code | A number of the CTA-861 list, looked up in the table of 84 television modes. |
| HDMI video code | A number from 1 to 4 in the HDMI vendor block, for four modes with 2160 lines. |
| Standard timing | A size and a refresh rate, looked up in the table of 81 monitor modes. |
| Established timing | One bit for one mode of the same table. |

A code, size or bit without a table entry is left out and counted. No formula
computes a timing. The tables hold progressive modes up to 297 MHz.

Some standard timings fit two modes of the table: one with a long pause between
two lines, for old tube monitors, and one with a short pause and a lower clock.
The short one is used when the monitor says it takes it. Before revision 4 an
EDID cannot say so, and every digital monitor counts as one that does. Linux has
the same rule.

Modes with the same timing values appear once. `edid.h` describes the merging
at `EdidParse`, and the order of the list.

A mode that came as a detailed timing gets the video code of the television mode
it equals. Only codes up to 64 are given that way, because older monitors do not
know the later ones.

A mode with an HDMI video code is announced in another way than the rest: its
number goes in the HDMI vendor packet, and the AVI packet has 0 as its video
code. The mode has the number in `HdmiVideoCode`. A monitor whose vendor block has
the part with these codes takes them for all four modes, so each of the four gets
its number, however the monitor named it. Linux does the same. `HdmiVideoPart` of
the monitor says whether the block has that part. An output sends such a monitor the
HDMI vendor packet in every mode.

## Rules to keep

- The blocks come from outside the computer. Check every length and offset in
  them against its block before it is used.
- A row of a table changes only together with its row in
  `testing/graphics/edid/expected_tables.h`. That file has the values in the
  form of the standards, and the library has porches.
- `g_edidVideoCodes` stays sorted by code.

## Tests

`testing/graphics/edid` builds the library and the limits of `bcm-display` with
ASan and UBSan. BUILDING.md ("EDID library and mode limits") describes the runs:

```sh
python3 testing/graphics/edid/edid_test.py --mutation-check
```
