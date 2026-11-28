# ucodec 打包与安装后验证（P2-4）

> 状态：**当前有效（2026-11-28，0.3.2）**。本文件说明 Debian 二进制包的
> 划分、许可/依赖边界，以及打包后的内容门禁与 autopkgtest 冒烟。
> 测试总纲仍是 [TESTING.md](TESTING.md)；本文件只覆盖“包”这一层。

## 1. 包划分

| 包 | 内容 | 许可 | 依赖关系 |
|---|---|---|---|
| `libucodec0` | `libucodec.so.0`、`libucodec-egl.so.0`、`ucodec-probe` | LGPL-3.0-or-later | 只 `Suggests: ucodec-26x`，**绝不** Depends 插件 |
| `libucodec-dev` | 公共头、CMake `find_package(ucodec)`、`ucodec.pc` / `ucodec-egl.pc` | LGPL-3.0-or-later | `Depends: libucodec0 (= ${binary:Version})` |
| `ucodec-26x` | `<libdir>/ucodec/plugins/libucodec-26x.so` | GPL-3.0-or-later（内含 x264/x265 GPL-2+） | `Depends: libucodec0 (= ${binary:Version})` |

- **GPL-free 核心包**：`libucodec0` 的 NEEDED 不含 `libx264`/`libx265`，
  核心二进制里也没有 x264/x265 编译单元。H.264/HEVC 软件编码只存在于
  `ucodec-26x`，由核心在运行时 `dlopen`。不装插件时链位诚实返回
  `UCODEC_ERR_UNSUPPORTED`（原因串带 `ucodec-26x`）。
- **包名规则**：GPL 伴侣包按 `ucodec-<family>` 命名（当前 `<family>` =
  `26x`），模块名 `libucodec-<family>.so`，与加载器的包名约定一致
  （`lib` 前缀和 `.so` 后缀去掉 = 包名）。插件包**不带版本后缀**，与源码
  同版本（`0.3.2`）；新增伴侣（如 `ucodec-svt`）沿用同一规则。核心不
  硬编码插件文件名，扫描插件目录即可，无需随插件发版。
- **版本**：三个二进制包来自同一源码版本，`libucodec-dev` 与
  `ucodec-26x` 用 `(= ${binary:Version})` 钉住核心，避免“旧头 + 新库”
  或“新插件 + 旧核心 ABI”的组合。版本号本身由用户拍板，打包改不自动
  bump。
- **许可文件**：`debian/copyright` 按文件段落列出 LGPL/GPL；`src/parse/`
  为规范重写，provenance 见 `docs/PROVENANCE.md`（另见仓库根 `NOTICE`、
  `LICENSES/`）。debhelper 把 `copyright` 装进每个包
  （`/usr/share/doc/<pkg>/copyright`）。
- **EGL 辅助**：`libucodec-egl.so` 始终单独成 `.so` 并随 `libucodec0`
  发布；核心库不链 EGL/GLESv2（NVENC 构建启用 NVDEC dma-buf 导出时例外，
  由 CMake 选项决定）。

## 2. 构建

```bash
dpkg-buildpackage -us -uc -b
# -> ../libucodec0_*.deb ../libucodec-dev_*.deb ../ucodec-26x_*.deb
#    以及自动生成的 -dbgsym 包
```

`debian/rules` 传入 `-DUCODEC_BUILD_TESTS=OFF -DUCODEC_BUILD_EXAMPLES=OFF`：
二进制包不携带测试树（测试语料生成器直接链 x264/x265，属于 dev-only），
安装后的运行验证由 `debian/tests/` 的 autopkgtest 负责，而不是在
`debian/rules` 里静默跑一套与发布形态不同的测试。

## 3. 内容门禁（不需要 root）

```bash
tests/packaging/check_debs.sh ..    # 参数：deb 所在目录
```

脚本直接读 `dpkg-deb -f/-c` 与解包后的 `readelf`/`nm`，断言：

- 三个包版本一致；`libucodec-dev`/`ucodec-26x` 钉住 `libucodec0`；
- `libucodec0` 只 `Suggests` 插件；包内只有运行时载荷（无头文件/
  pkg-config/CMake/插件）；核心 `.so` 无 x264/x265、无 libav* NEEDED，
  非 NVENC 构建无 EGL/GLESv2 NEEDED；
- 核心导出 `ucodec_*` 入口（完整 29+2 逐符号 diff 仍由 `abi_exports`
  CTest 在构建树执行）；
- `ucodec-26x` 只装插件模块，NEEDED 同时含 x264/x265，动态导出仅
  `ucodec_plugin_entries_v1`；
- 每个包都有 `/usr/share/doc/<pkg>/copyright`。

脚本不安装、不写系统目录，适合 CI/发布前每次出包后执行。

## 4. autopkgtest（安装后冒烟）

`debian/tests/control` 定义两个测试，均为纯软件路径、不需要 GPU：

| 测试 | 安装的包 | 断言 |
|---|---|---|
| `core-smoke` | `libucodec0` + `libucodec-dev`（**不装** `ucodec-26x`） | `ucodec-probe` 退出 0 且输出完整 JSON；pkg-config 能编译纯 C 消费者；API 边界（NULL/非法枚举/平面数/状态串）；VP9 软件编码→解码 5/5 帧回环；H.264/HEVC 软编返回 `UNSUPPORTED`，缺失插件回调上报 `ucodec-26x`，`ucodec_plugin_query` 为 `loaded=0` |
| `plugin-smoke` | `libucodec0` + `ucodec-26x` + `libucodec-dev` | 插件经**安装布局** `<libdir>/ucodec/plugins/libucodec-26x.so` 被发现（`$HOME`/`$XDG_DATA_HOME`/`UCODEC_PLUGIN_PATH` 都指向空临时目录）；`ucodec_plugin_query` 的 ABI/包名/模块名/`loaded_path` 正确；H.264 与 HEVC 软编→软解各 5/5 帧回环 |

两个测试都先 `cc ... $(pkg-config --cflags --libs ucodec)` 编译真实消费者，
因此同时验证头文件、`.pc`、soname 与运行时查找。运行日志默认写 stderr，
`control` 里用 `Restrictions: allow-stderr` 放行；断言只看 stdout 与退出码。

`core-smoke` 必须排在 `plugin-smoke` 之前：autopkgtest 按 control 顺序执行
并按测试累加安装 `Depends`，前者需要一个没有 `ucodec-26x` 的测试床。若插件
仍可见，`core-smoke` 会明确失败（不静默 SKIP），不会产生假绿。

运行方式（任选其一，均需 root/隔离环境）：

```bash
# 1) 容器/VM 内：把 deb 和源码树交给 autopkgtest
autopkgtest ../libucodec0_*.deb ../libucodec-dev_*.deb ../ucodec-26x_*.deb . -- null

# 2) schroot / LXC / qemu 测试床（推荐用于发布门禁）
autopkgtest -B ../ucodec_*.changes -- schroot <chroot-name>
```

`-- null` 直接在当前系统安装被测算出的包并跑测试，只适合一次性容器或
CI runner；正式发布记录请用隔离测试床并在 HANDOFF 写明发行版。

开发机没有 root 时，可用 `dpkg-deb -x` 把三个包解到同一前缀，配合
`PATH`/`LD_LIBRARY_PATH`/`PKG_CONFIG_SYSROOT_DIR` 跑同一套脚本；这只作为
预检，不能替代上面的真实安装。

## 5. 手工安装冒烟（可选，用于应用接入）

```bash
sudo dpkg -i libucodec0_*.deb libucodec-dev_*.deb
ucodec-probe | grep -E 'has_vaapi|codecs'
cc app.c $(pkg-config --cflags --libs ucodec) -o app && ./app

sudo dpkg -i ucodec-26x_*.deb        # 可选 GPL 插件
ucodec-probe                          # 仍退出 0；能力位不因插件改变
```

应用侧自行下载插件时，把 `libucodec-26x.so` 放到
`$XDG_DATA_HOME/ucodec/plugins/`（或 `$HOME/.local/share/ucodec/plugins/`）
后调用 `ucodec_plugin_rescan()`，再重试 create；库不做网络 I/O，也不校验
发行版签名。查询缺失包名用 `ucodec_plugin_query()`，或注册
`ucodec_plugin_set_missing_cb()` 在创建失败时收到通知。

## 6. 发布前打包检查

- [ ] `dpkg-buildpackage -us -uc -b` 成功；
- [ ] `tests/packaging/check_debs.sh ..` 全绿；
- [ ] `autopkgtest` 的 `core-smoke` 与 `plugin-smoke` 都 PASS；
- [ ] `libucodec0` 的 `Suggests` 仍只有 `ucodec-26x`，核心 NEEDED 无
      x264/x265/libav*；
- [ ] 三个包的 `debian/copyright` 与源码 `LICENSES/`/`NOTICE` 一致；
- [ ] 版本号由用户拍板，打包改动不自行 bump。
