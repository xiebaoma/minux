# sbase 0.1 `cksum`

本目录固定使用 suckless sbase 0.1 官方发布包。[发布包](https://dl.suckless.org/sbase/sbase-0.1.tar.gz) · [官方 SHA-256](https://dl.suckless.org/sbase/sha256sums.txt)

```text
86f6bb67bcc7df3ba7a3f11da72eaeb2cf58c23e9a35a7dbcd316395d934c634  sbase-0.1.tar.gz
```

以下文件按发布包中的原始路径和内容收录。

- `cksum.c`
- `arg.h`
- `libutil/eprintf.c`
- `libutil/fshut.c`
- `LICENSE`

`util.h` 是 Minux 为这组源码裁剪的头文件，保留 `eprintf`、`weprintf` 和 `fshut` 的声明，并通过 `arg.h` 提供参数解析宏和 `argv0` 声明。去掉了上游公共头中其他工具使用的声明，以及 `regex.h` 和 `compat.h` 等依赖。

源码随仓库分发，发布包可用于核对来源。正式和测试 initramfs 中的 `/bin/cksum` 均静态链接 Minux libc。
