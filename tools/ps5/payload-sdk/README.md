# The payload-ELF SDK

PS5SX3's payload ELFs run outside the title: the toast relay (embedded in the eboot), the PS5SX3 Helper and the installer. Each
carries the start-up code of the [ps5-payload-dev SDK](https://github.com/ps5-payload-dev/sdk), which quits at once on a firmware
it has no kernel offsets for. v0.42, which the title still uses for its import stubs, knows firmware up to 13.60.

`tools/ps5/setup-toolchain.sh --only payload-sdk` makes `<toolchain>/ps5-payload-sdk-1442`, the SDK they are built with
(`PS5_PAYLOAD_ELF_SDK`, 2026-12-24):

- the v0.50 release, checked against its SHA-256;
- `crt1.o` built from the SDK's main branch at `dfcd88c` (firmware 14.23, 14.40 and 14.42; everything that changed since
  v0.50 is in `crt/`);
- `crt-iommu-on-demand.patch` (the same patch as PS5SX2's payload SDK): since v0.43 the start-up code searches kernel memory
  for the IOMMU's softc at every start, on every firmware, reading 8 bytes at a time down from `allproc`, and quits when it finds
  none. Only the `kernel_iommu_*` calls and the `kernel_set_qaflags`-type writes from 7.00 need it; no PS5SX3 payload makes
  them (the helper's `kernel_set_ucred_caps` and `kernel_set_ucred_authid` write through the pipe), so the search runs on first
  use. The direct-map base is still read at the start (four reads), but its absence no longer stops a payload that does not
  need it.

`tools/ps5/check-loader-elf.py --fw 14.42` runs on every payload ELF as it is built and fails one linked with an older SDK.

The SDK's start-up code and this patch are GPL-3.0-or-later. They go into the separate payload ELFs only, never into the
title's own link.
