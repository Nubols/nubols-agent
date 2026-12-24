# Third-party notices

Nubols' own code is MIT licensed. The files below retain their upstream
licenses and copyright notices; the root LICENSE does not replace them.
Include this file and the licenses directory with source and binary releases.

| Component | Included files | Version / origin | License |
| --- | --- | --- | --- |
| yyjson | `src/yyjson.c`, `include/yyjson.h` | ibireme/yyjson 0.13.0 | MIT |
| cpp-httplib (modified) | `include/httplib.h`, `src/httplib.cc` | yhirose/cpp-httplib 0.43.1, split in two files, with a fix for requests without a body | MIT |
| linenoise (modified fork) | `src/linenoise.c`, `include/linenoise.h` | antirez/linenoise; upstream notices retained, original revision not recorded | BSD-2-Clause |
| nanobench formatting configuration (adapted) | `.clang-format` | martinus/nanobench LLVM-based configuration | MIT |

License texts are in [licenses](licenses/). The vendored cpp-httplib header
carries Copyright (c) 2026 Yuji Hirose, in addition to the upstream license
text.

Upstream sources:
- https://github.com/ibireme/yyjson/tree/0.13.0
- https://github.com/yhirose/cpp-httplib/tree/v0.43.1
- https://github.com/antirez/linenoise
- https://github.com/martinus/nanobench

libcurl and OpenSSL are linked system dependencies, not vendored here.
Release packages that redistribute dependency libraries must include the
licenses and notices for those exact library builds. Compiler runtimes and
optional profiling dependencies likewise need checking for each binary package.
