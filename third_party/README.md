# third_party

构建所需的全部第三方依赖，均为 **header-only**，随仓库提供，无需外部检出。

| 目录 / 文件 | 库 | 版本 | 许可证 | 来源 |
|---|---|---|---|---|
| `zrqueue.h` | zrqueue | 1.12.0（`ZRQUEUE_VERSION 11200`） | MIT（见 `LICENSE.zrqueue`） | https://github.com/bolidezhang/zrqueue |
| `zrlog.h` | zrlog | 2.5.5（`ZRLOG_VERSION 20505`） | **无许可证文件**（见下方说明） | https://github.com/bolidezhang/zrlog |
| `fmt/include/fmt/` | {fmt} | 12.1.0（`FMT_VERSION 120100`） | MIT（见 `LICENSE.fmt`） | https://github.com/fmtlib/fmt |

只复制了构建所需的头文件，未包含各库的测试、基准、文档与 git 历史。

## 更新方式

从上游检出目录整体替换，然后确认版本宏未变（或同步更新上表与
[CLAUDE.md](../CLAUDE.md) 的依赖表）：

```bash
cp <zrqueue 检出>/zrqueue.h            third_party/
cp <zrlog 检出>/zrlog.h                third_party/
cp -r <zrlog 检出>/fmt/include/fmt     third_party/fmt/include/
```

## 覆盖默认路径

CMake 默认从本目录取头文件。要用其他位置的检出（例如调试上游分支）：

```bash
cmake -S . -B build \
  -DZRM_ZRQUEUE_INCLUDE_DIR=D:/work/zrqueue \
  -DZRM_ZRLOG_INCLUDE_DIR=D:/work/zrlog \
  -DZRM_FMT_INCLUDE_DIR=D:/work/zrlog/fmt/include
```

注意：这三个是 `CACHE` 变量，一旦写入 `build/CMakeCache.txt` 就固定下来。
改了 `third_party/` 的内容后，需要删掉缓存或显式 `-D` 覆盖才会生效。

## zrlog 的许可证缺口

zrlog 仓库**没有 LICENSE 文件**。按著作权默认规则，无许可证即未授予复制、
修改、分发权。当前仅在本地开发中使用；若要对外发布本项目（尤其分发二进制或
源码），必须先向 zrlog 作者取得明确授权，或替换为其他日志方案。
评估见 [docs/07](../docs/07-dependency-assessment.md)。
