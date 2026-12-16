# libccd

Source: https://github.com/danfis/libccd
Release: v2.1
Commit: 7931e764a19ef6b21b443376c699bbc9c6d4fba8
License: BSD-3-Clause; see BSD-LICENSE.

Runtime sources and headers only; upstream tests are not included.
Built statically into CCEngine, with double precision and no extra runtime DLL.
Local changes: generated config.h; bounded EPA iterations returning -3 on exhaustion;
guarded the existing MSVC CRT warning macro against redefinition.
Additional local changes (2026-12-10): propagate GJK iteration exhaustion as -4;
avoid normalizing a zero-depth EPA direction; match fixed simplex loop counters
to int and diagnostic vertex IDs/format strings to size_t (MSVC C4267).
The GJK boolean intersection API still collapses errors to false; CCEngine uses
the penetration API and reports allocation/iteration errors separately.
