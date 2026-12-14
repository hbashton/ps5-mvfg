# Native x86-64 execution probe

This PS5 ELF checks a potential low-overhead execution substrate for a Linux
guest: an x86-64 instruction fragment runs directly on the console CPU, while
its Linux `write` syscall is rewritten to `int3` and handled by the PS5
process. The signal-context offsets and direct-memory technique are based on
the console research in [Kanfium/Warp at commit
134573bc94e6986724996739477803d212ec5183](https://github.com/Kanfium/Warp/tree/134573bc94e6986724996739477803d212ec5183).
The probe implementation here is separate from Warp's GPL-3.0 code.

Build with the PS5 Payload SDK:

```sh
PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk \
  bash toolchain/native-x86/build-probe.sh /tmp/ps5-linux-native-probe.elf
```

Run `ps5-linux-native-probe.elf` through the same console ELF loader used for
GTA6-FM. It writes the result to `/data/gta6-fm/native-x86-probe.log`.
It reserves 128 MiB of PS5 direct memory (64 MiB guest RAM plus a 64 MiB
executable region), matching Warp's documented minimum-size executable-memory
stage; a smaller mapping can report RWX while still faulting when executed.

**Scope:** this is a hardware gate for direct x86 execution, executable direct
memory, and one Linux syscall trap. It does not load a Linux ELF, provide a
Linux dynamic linker or threads, or prove Soloist playback. Those are separate
requirements for the native Soloist runtime.
