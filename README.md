<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="misc/logo/banner-dark-theme.svg">
    <img src="misc/logo/banner-light-theme.svg" alt="dbdcx" width="180">
  </picture>
</p>
<p align="center"><strong>Lua</strong></p>

---

A [dbdcx](https://github.com/dbdcx/dbdc-extension-sdk) extension that runs Lua scripts in queries, like the extension
lua of DuckDB: `lua('return "Hello " .. context', 'World')`. The table functions `lua_table` and `lua_each` return the
rows that a script emits. [More](docs/lua.md).

```sh
bazel build //:lua   # bazel-bin/lua.wasm
bazel test //...
```

`dbdcx.yaml` declares the extension. A tag `v<version>` publishes a signed release, with the workflow of the SDK.
