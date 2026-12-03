# Private Mooncake wheel

Stage these three Linux binaries next to this file in the private Mooncake
checkout:

- `libmooncake_dfe.so.1`
- `libmooncake_ahe.so.1`
- `mc_copy_kernel.co`

Build the providers against this checkout's Store ABI headers in the target
Linux/HIP build environment. From the root of the transition branch:

```bash
bash private/package_private_ext.sh
install -m 0644 private/dist/{libmooncake_dfe.so.1,libmooncake_ahe.so.1,mc_copy_kernel.co} plugins/
```

`install` copies the library contents behind the versioned symlinks. Use the
same staging step with the build output from the private extension repository.
Commit these binaries with the matching host revision in the private
Sourcefind Mooncake repository and distribute the resulting wheel internally.

```bash
GOPROXY='https://goproxy.cn,https://goproxy.io,direct' \
    bash scripts/variant_build.sh --shca --hip --etcd --bundle-private-ext
```

The wheel in `mooncake-wheel/dist/` carries the three files under
`mooncake/plugins/`. After installation, the loader looks only in this
directory beside the installed native Store libraries and executables. The
target still needs the compatible HIP/DTK runtime required by AHE.

Set `MOONCAKE_ENABLE_EXT=0` before starting Mooncake to run the baseline.
