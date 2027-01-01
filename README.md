# ReDroid 14 x86_64 — experimental AMD GBM allocator build

本仓库是 [remote-android/gbm_gralloc](https://github.com/remote-android/gbm_gralloc)
提交 `a8874a18ad7884ea713f45047efad080fe973712` 的源码快照及小型构建方案（不是完整 Android 源码）。
保留上游 MIT 许可与声明。目标：TrueNAS SCALE 25.04.2.6 / Linux 6.12.15 /
AMD Cezanne Radeon Vega 1002:1638 / ReDroid 14 x86_64。

**实验性修复，尚未完成 Android NDK 编译和真实 AMD GPU 验证。**
GitHub Actions 会在 x86_64 免费标准 Runner 上编译；如果选定镜像或 HAL ABI
不兼容，流程会明确失败，不应强制替换。该项目不重新编译 AOSP、Binder、Mesa，
也不修改 Android 的 build type、设备身份、ADB、ARM 转译或安全设置。

## 改动

- 上游 2022 源码已经正确给 RGBA_1010102 设置 4 B/pixel，RGBA_FP16 设置 8 B/pixel；
  此构建选择该源码，并额外阻止未知像素格式在 stride 计算中成为零除数。
- 不支持的格式返回 EINVAL；不伪造格式、不写死陌生格式的字节数。
- 如果 GBM 给出分配错误，清理时保留 errno，避免空 buffer 被 HAL 误报为成功。
- 本地使用模拟 HAL 调用执行真实分配函数，检查 1010102 / FP16、未知格式、
  无 GBM 映射、空 stride、分配失败；没有执行 GPU 驱动。
- 参考相似问题：[ReDroid #930](https://github.com/remote-android/redroid-doc/issues/930)。
  该报告不是针对本机 Android 14 的确证，不使用其他版本二进制内的固定地址补丁。

## GitHub Actions

1. Fork 上游仓库： https://github.com/remote-android/gbm_gralloc/fork
2. 在 Fork 的本地克隆中提交本包内的修改（或者按附带的 `amd-gbm.patch` 执行
   `git apply --check amd-gbm.patch` 再 `git apply amd-gbm.patch`）。
3. 若 Fork 默认禁用 Actions，打开 Actions 并启用工作流。
4. 在 Actions 选择 **Build ReDroid 14 GBM HAL (x86_64)**，手动 Run workflow。
   后续对 master/main/amd-gbm 的 push 自动触发。
5. 默认公共镜像：`redroid/redroid:14.0.0_64only-latest`。
   如果实际使用的是包含 ARM 转译的其他 Android 14 x86_64 镜像，请尽量在
   workflow 输入中指定**完全相同**的公共镜像 digest。不要把不匹配的构建产物
   装进不同基底，私有镜像则需要单独配置认证，当前流程未配置。
6. 等待所有 job 通过，下载 Artifact `redroid14-gbm-x86_64`。若失败，将编译日志
   保存并提供给维护者排查，不使用不完整的 .so。

CI 使用 Android API 34 / NDK r26d (26.3.11579264)，仅检出 AOSP 14 所需头文件，
将所选 Docker 镜像真实的 Bionic vendor/system 依赖用于链接。保留镜像 digest、
ELF 动态依赖、HAL 符号检查结果与文件哈希。若镜像布局、AOSP gralloc handle ABI、
动态依赖或 SDK 不符，立即停止。CI 不模拟真实 GPU，不运行 Android 系统。

## 在 TrueNAS 上部署（仅限 Actions 成功后）

将 Artifact 完整解压到 NAS 独立目录。里面有 `gralloc.gbm.so`、`Dockerfile`、
`build-info.txt`、ELF 信息和 `SHA256SUMS`。先确认 base image 与当前容器一致：

```bash
sudo docker inspect <当前容器名> --format '{{.Config.Image}} {{.Image}}'
cat build-info.txt
sha256sum -c SHA256SUMS
```

**不要覆盖已有容器或 /data，也不要在运行中的 Android 内热替换 HAL。**
优先备份 TrueNAS App 配置，在新的数据目录和端口启一个测试实例，
先停止旧 GPU 容器，再使用测试实例（不要让两个 Android 同时共享 /data）。

```bash
sudo docker build -t redroid14-gbm-amd:trial .
```

在 TrueNAS App 中将镜像改为上述派生镜像（如果 TrueNAS UI 无法使用本地镜像，
先通过 SSH 用独立 Docker 容器测试；不自动推送到外部 registry）。
保留之前工作正常的 Binder 设备配置、参数、ARM 转译和权限，测试时启用
实际 GPU 模式，映射 /dev/dri（renderD128）。例如原启动参数中显式加入
`androidboot.redroid_gpu_mode=host`（请保留现有实际镜像对应的其他启动参数）。
请勿为测试而卸载 Binder 模块。

在 Windows PowerShell 运行：

```powershell
.\adb.exe -s $device shell getprop sys.boot_completed
.\adb.exe -s $device shell getprop ro.hardware.gralloc
.\adb.exe -s $device shell dumpsys SurfaceFlinger | Select-String '^GLES:'
.\adb.exe -s $device logcat -d -b crash
.\adb.exe -s $device logcat -d | Select-String 'GRALLOC-GBM|Fatal signal|SIGFPE|allocator|amdgpu'
```

验证顺序：ADB 启动完成、SurfaceFlinger 使用 AMD/Mesa 而非 SwiftShader、
scrcpy 连续稳定、游戏进入画面，以及 host 模式下的反复启动。宿主机另开 SSH
观察 `sudo journalctl -kf`。若出现 kernel oops、重启或 allocator 崩溃，
停止测试并恢复原镜像和 CPU guest 模式；这一局部修复不保证解决 Mesa/Vulkan、
GPU 内核或其他硬件问题。

## 回滚

停止试验容器，在 TrueNAS App 中恢复原始镜像及原始参数，使用原数据目录。
不删旧镜像、不卸载 Binder，也不修改 TrueNAS 内核。
