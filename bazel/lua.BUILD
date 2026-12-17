# The BUILD file of the sources of Lua (MODULE.bazel): its library, without the interpreter and the compiler, and without
# the libraries that the extension leaves out (io, os, package and debug, src/script.cc), whose files and processes WASI
# does not have.
load("@rules_cc//cc:cc_library.bzl", "cc_library")

config_setting(
    name = "wasi",
    constraint_values = ["@platforms//os:wasi"],
)

cc_library(
    name = "lua",
    srcs = glob(
        [
            "src/*.c",
            "src/*.h",
        ],
        exclude = [
            "src/ldblib.c",
            "src/linit.c",
            "src/liolib.c",
            "src/loadlib.c",
            "src/loslib.c",
            "src/lua.c",
            "src/luac.c",
        ],
    ),
    hdrs = [
        "src/lauxlib.h",
        "src/lua.h",
        "src/luaconf.h",
        "src/lualib.h",
    ],
    # Lua raises errors with longjmp, to the setjmp of the protected call. wasi-sdk has them with the exception handling
    # of WebAssembly: the compiler turns setjmp into a block that catches what longjmp of libsetjmp throws. The
    # instructions are those with exnref, which Wasmtime and the browsers run; Wasmtime does not run the legacy ones.
    #
    # WASI has no signals, so what hooks set needs no sig_atomic_t of <signal.h>, which it has only with an emulation.
    copts = select({
        ":wasi": [
            "-Dl_signalT=int",
            "-mllvm",
            "-wasm-enable-sjlj",
            "-mllvm",
            "-wasm-use-legacy-eh=false",
        ],
        "//conditions:default": [],
    }),
    linkopts = select({
        ":wasi": ["-lsetjmp"],
        "//conditions:default": [],
    }),
    strip_include_prefix = "src",
    visibility = ["//visibility:public"],
)
