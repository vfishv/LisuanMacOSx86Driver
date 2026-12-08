# Lisuan 7G100 macOS AI 推理适配指南（Ollama / llama.cpp）

> 适用环境：macOS x86_64（实测 macOS 26.5.2 Tahoe，Intel Core i9-12900K + Lisuan 7G100 12 GB），已部署本仓库的 `NVMTLDriver.bundle` 与 `/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib` + `lisuan_icd.json`。

---

## 1. 背景与架构选择

### 1.1 为什么官方 Ollama 在 Intel macOS 上默认纯 CPU 运行

查看 `/Applications/Ollama.app/Contents/Resources/` 可知，官方 macOS `x86_64` 版 Ollama（实测 `0.40.21`）仅随包分发 `libggml-cpu-*.so`（14 份指令集变体）与 `libggml-blas.so`（Accelerate），**未附带 `libggml-metal.so` 或 `libggml-vulkan.so`**（`mlx_metal_v4/` 仅含 `arm64` 切片，`mlx_metal_v3/` 虽为 universal 但未被 x86_64 GPU 发现链路使用）。因此默认启动时 Ollama 仅上报 `id=cpu total_vram="0 B"`。

### 1.2 为什么首选原生 Vulkan 后端（`libggml-vulkan.so`）而非 Metal 后端

| 维度 | 原生 Vulkan（`libggml-vulkan.so`，推荐） | Metal 转译（`libggml-metal.so`） |
|---|---|---|
| 调用路径 | `ggml-vulkan` → `libvulkan.1.dylib` → `libvulkan_lisuan.dylib` | `ggml-metal` → `NVMTLDriver` → AIR→SPIR-V → `libvulkan_lisuan.dylib` |
| 着色器编译 | 构建期由 `glslc` 离线生成 SPIR-V | 运行期由 `MTLCompilerService` 现场编译（冷启动 ~19 s）+ 在线翻译 |
| GPU 发现耗时 | **~0.24 s**（零环境变量自动识别） | ~0.93 s（需给 `ggml-metal-device.m` 打延迟初始化补丁） |
| 可用显存上限 | **11.4 GiB 总计 / 9.7 GiB 可用** | 受 Metal 映射上限约 8.0 GiB |
| 当前状态 | **17/17 量化类型 217/217 全过，Ollama 实机 `100% GPU` 验通** | 加载 25/25 层成功，但 warmup 触发 translator `%cond59` 缺陷（见第 5.3 节） |

---

## 2. 针对 Lisuan 7G100 与 Ollama 的 4 项关键修复

完整补丁文件位于 [`patches/llama-cpp-59b716523-lisuan-vulkan.patch`](patches/llama-cpp-59b716523-lisuan-vulkan.patch)（基于与 Ollama `0.40.21` ABI 精确匹配的 `llama.cpp` 提交 `59b716523`，`GGML_VERSION = 1.1.1`）：

1. **修复 `Q8_0` 推理乱码（7G100 `libSC.so` 有符号 `unpack8(int32_t)` 缺陷）**
   - **现象**：`q4_0` / `q5_0` / `q4_K` / `q6_K` 算子测试全部通过，唯独 `q8_0` 的 `MUL_MAT` 全部失败（`ERR ≈ 1.0`），导致含 `q8_0` 张量的模型（如 `Qwen2.5-0.5B-Q4_K_M` 含 13 个 `q8_0` 张量）输出乱码。
   - **根因**：`dequant_funcs.glsl`、`mul_mm_funcs.glsl`、`flash_attn_dequant.glsl` 使用 `unpack8(int32_t(...)).xy`（SPIR-V 有符号 `OpBitcast i32 -> v4i8`）解包 `block_q8_0_packed16`，而 7G100 驱动内置 SPIR-V 编译器 `libSC.so` 对该指令存在误编；直接使用 `int8_t` 的 `dequant_q8_0.comp`（`GET_ROWS`）与无符号 `unpack8(uint32_t)`（`q4_K`）均正常。
   - **修复**：在 3 个着色器文件中改用 32 位算术移位 `(q << 24) >> 24` 与 `(q << 16) >> 24` 符号扩展提取有符号字节，保持 2 字节对齐读取带宽的同时彻底避开该编译缺陷。

2. **修复 `mul_mm` 大 batch 寄存器溢出（27.2× 提速）**
   - **现象**：`mul_mat_vec`（`n=1..5`）可达 `472–516 GFLOPS`，但 `n >= 8` 切入 `mul_mm.comp` 后暴跌至 `47–55 GFLOPS`，`n=512` 仅 `26.2 GFLOPS`（`2,292 ms`），192 token prompt 预填充卡顿超 35 s。
   - **根因**：原版 `mul_mm.comp` 用 `layout(constant_id = ...)` specialization constant 定义 `BM/BN/WM/WN/WMITER/TM/TN`，导致 `glslc -O` 在生成 SPIR-V 时无法展开内层循环与标量替换（SROA），大尺寸累加数组 `sums[]`（128×128 tile 下每线程 128 个 float）被 7G100 溢出到外部显存栈。
   - **修复**：在非 `COOPMAT` 路径将 tile 参数固化为编译期常量 `64×32`（`BLOCK_SIZE=128, BM=64, BN=32, BK=32, WM=32, WN=16, WMITER=1, TM=2, TN=2`，单线程仅 16 个 float 累加器），使 `glslc -O` 完全展开内层循环并将 `sums[]` / `cache_a[]` 保留在寄存器中，同步更新 `ggml-vulkan.cpp` 中 `s/m/l_warptile`、`_mmq`、`_id`、`_mmqid` 及 `tc_bf16_fb` 的分派参数。实测 `MUL_MAT(q4_K, m=4096, n=512, k=14336)` 由 **`2,292 ms (26.23 GFLOPS)` 提升至 `84.36 ms (712.77 GFLOPS)`（27.2×）**。

3. **修复 `VK_EXT_memory_budget` 可用显存误报（2.2 GiB → 9.7 GiB）**
   - **现象**：`libvulkan_lisuan.dylib` 在 `VK_EXT_memory_budget` 中对 `11579 MiB` 设备本地堆上报了 `heapBudget = 23350 MiB`（超出 `heap.size`，违反 Vulkan 规范）和 `heapUsage = 9285 MiB`，被 `std::min(budget, heap.size) - usage` 算成仅剩 `~2.2 GiB`，导致 7B/8B 模型无法全量装入显存。
   - **修复**：在 `ggml_backend_vk_get_device_memory()` 中检测 `budgetprops.heapBudget[i] > heap.size` 时，回退按 `heap.size × 85%` 上报可用显存（总计 `11.4 GiB`，可用 **`9.7 GiB`**，为 macOS WindowServer 保留 ~1.7 GiB 余量）。

4. **兼容原版 `libggml-blas.so`（不删改 Ollama 原生文件）**
   - **现象**：Ollama `0.40.21` 枚举设备时将 0 显存的 `BLAS: Accelerate` 计入下标 `0`，导致给唯一的 `Vulkan0` 分配 `FilterID=1` 并向 `llama-server` 传入 `GGML_VK_VISIBLE_DEVICES=1`，触发 `Invalid device index 1` 从而静默回退到 CPU。
   - **修复**：在 `ggml_vk_instance_init()` 解析 `GGML_VK_VISIBLE_DEVICES` 时，若 `num_available_devices == 1 && tmp == 1` 则自动映射到 `0`，从而无需删除或修改 `/Applications/Ollama.app` 内的任何原版文件。

---

## 3. 从零构建、部署与卸载步骤

### 3.1 安装构建依赖（Homebrew）

```bash
brew install vulkan-loader shaderc spirv-headers cmake ninja
```

- 运行期依赖：`/usr/local/opt/vulkan-loader/lib/libvulkan.1.dylib`（`vulkan-loader`）与 `/Library/GPUBundles/nvmtl/lisuan_icd.json` + `libvulkan_lisuan.dylib`。
- 构建期依赖：`glslc`（`shaderc`）与 `spirv-headers`。

### 3.2 核对当前 Ollama 内嵌的 `llama.cpp` 提交

Ollama 升级后务必先核对内嵌版本（确保 `GGML_VERSION` 与 `GGML_BACKEND_API_VERSION` ABI 一致）：

```bash
/Applications/Ollama.app/Contents/Resources/llama-server --version
```

`Ollama 0.40.21` 对应：`version: 1 (59b716523)`，`libggml-base.1.1.1.dylib`。

### 3.3 拉取源码、打补丁并编译 `libggml-vulkan.so`

```bash
REPO_DIR="/Users/q/Documents/GitHub/LisuanMacOSx86Driver"
WORK_DIR="/tmp/llama-cpp-59b716523"

rm -rf "$WORK_DIR" && mkdir -p "$WORK_DIR"
git -C "$WORK_DIR" init
git -C "$WORK_DIR" fetch --depth 1 https://github.com/ggml-org/llama.cpp.git 59b716523f1ba73be12a9f0f51eb4c072b7fa523
git -C "$WORK_DIR" checkout FETCH_HEAD

git -C "$WORK_DIR" apply "$REPO_DIR/patches/llama-cpp-59b716523-lisuan-vulkan.patch"

cmake -S "$WORK_DIR" -B "$WORK_DIR/build-vulkan" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON \
  -DGGML_BACKEND_DL=ON \
  -DGGML_CPU=OFF \
  -DGGML_METAL=OFF \
  -DGGML_BLAS=OFF \
  -DGGML_VULKAN=ON \
  -DLLAMA_BUILD_COMMON=OFF \
  -DLLAMA_BUILD_TESTS=OFF \
  -DLLAMA_BUILD_EXAMPLES=OFF \
  -DLLAMA_BUILD_TOOLS=OFF \
  -DLLAMA_BUILD_SERVER=OFF

cmake --build "$WORK_DIR/build-vulkan" --target ggml-vulkan -j16
```

### 3.4 部署到 `Ollama.app`（非破坏式，无需 `sudo`）

仅在 `/Applications/Ollama.app/Contents/Resources/` 下新增两个文件，利用 Vulkan Loader 默认搜索 `<exe_dir>/vulkan/icd.d/` 的机制实现**零环境变量**自动发现 7G100：

```bash
cp "$WORK_DIR/build-vulkan/bin/libggml-vulkan.so" \
   /Applications/Ollama.app/Contents/Resources/libggml-vulkan.so
chmod 755 /Applications/Ollama.app/Contents/Resources/libggml-vulkan.so
codesign --force --sign - /Applications/Ollama.app/Contents/Resources/libggml-vulkan.so

mkdir -p /Applications/Ollama.app/Contents/Resources/vulkan/icd.d
ln -sf /Library/GPUBundles/nvmtl/lisuan_icd.json \
       /Applications/Ollama.app/Contents/Resources/vulkan/icd.d/lisuan_icd.json
```

重启 `Ollama.app` 生效：

```bash
osascript -e 'tell application "Ollama" to quit' 2>/dev/null || true
sleep 1
pkill -f "/Applications/Ollama.app/Contents/Resources/ollama serve" 2>/dev/null || true
open -a /Applications/Ollama.app
```

### 3.5 验证与卸载

查看 GPU 自动发现日志：

```bash
grep -E "inference compute|vram-based|gpu memory" ~/.ollama/logs/server.log | tail -n 10
```

正常输出示例：

```text
msg="inference compute" id=0 filter_id=1 library=Vulkan compute=0.0 name=Vulkan0 description="LISUAN 7G100 Series Graphics" type=discrete total="11.4 GiB" available="9.7 GiB"
msg="vram-based default context" total_vram="11.4 GiB" default_num_ctx=4096
```

运行任意模型后执行 `ollama ps`，确认 `PROCESSOR` 列显示 **`100% GPU`**。

如需彻底还原回原版 Ollama：

```bash
rm -rf /Applications/Ollama.app/Contents/Resources/libggml-vulkan.so \
       /Applications/Ollama.app/Contents/Resources/vulkan
```

然后重启 `Ollama.app` 即可。

---

## 4. 实机验证与性能数据

### 4.1 算子正确性（`test-backend-ops test -b Vulkan0`）

17 种浮点与量化 `MUL_MAT` 类型共 **217/217 用例 100% PASS**（`GET_ROWS`、`RMS_NORM`、`ROPE`、`SOFT_MAX`、`ADD` 等基础算子均已同步验证）：

| 类型 | 用例通过数 | 类型 | 用例通过数 | 类型 | 用例通过数 |
|---|---|---|---|---|---|
| `f32` | 16/16 | `q5_0` | 7/7 | `q5_K` | 12/12 |
| `f16` | 16/16 | `q5_1` | 7/7 | `q6_K` | 12/12 |
| `bf16` | 16/16 | `q8_0` | 7/7 | `iq4_nl` | 7/7 |
| `q4_0` | 7/7 | `q2_K` | 12/12 | `iq4_xs` | 13/13 |
| `q4_1` | 7/7 | `q3_K` | 12/12 | `iq3_s` | 13/13 |
| — | — | `q4_K` | 37/37 | `iq2_s` | 13/13 |

### 4.2 算子吞吐（`test-backend-ops perf -b Vulkan0`）

- `MUL_MAT(q4_K, m=4096, n=1, k=14336)`：`248.85 us`（`471.93 GFLOPS`）
- `MUL_MAT(q4_K, m=4096, n=3, k=14336)`：`682.05 us`（`516.56 GFLOPS`）
- `MUL_MAT(q4_K, m=4096, n=512, k=14336)`：修复前 `2,292 ms`（`26.23 GFLOPS`）→ 修复后 **`84.36 ms`（`712.77 GFLOPS`，27.2×）**

### 4.3 端到端 Ollama 推理对比（`Qwen2.5-0.5B-Instruct-Q4_K_M`）

| 后端 | 设备 | 显存占用 / 卸载率 | Prefill（热身/长文本） | Decode（生成） |
|---|---|---|---|---|
| CPU 基线 | Intel Core i9-12900K（24 线程） | 0% GPU（579 MB RAM） | `430.9 tok/s` | `26.4–28.5 tok/s` |
| **Vulkan（本次适配）** | **Lisuan 7G100（12 GB）** | **`100% GPU`（483 MB VRAM，25/25 层）** | **`510.5 tok/s`**（182 tok / 356.5 ms） | **`39.0–47.6 tok/s`** |

> 注：0.5B 属于极小模型，受单步调度开销影响较明显；在 7B/8B（约 4.5–5.5 GB Q4_K_M）及 14B（约 8.5 GB Q4_K_M）模型上，GDDR6 显存带宽优势会进一步放大。

---

## 5. 已知注意事项与后续方向

### 5.1 本机代理 TUN（Fake-IP）导致 `ollama pull` 失败

若本机代理开启了 TUN Fake-IP（分配 `198.18.x.x`），Ollama 拉取模型重定向到 Cloudflare R2 时会触发 SSRF 拦截：

```text
redirect target not allowed: ... resolves to non-public 198.18.x.x
```

解决方法（二选一）：
- 启动 Ollama 时或通过 `HTTPS_PROXY=http://127.0.0.1:7897` 走显式 HTTP 代理端口（不经 Fake-IP DNS 解析）；
- 在代理规则中将 `*.r2.cloudflarestorage.com` 与 `registry.ollama.ai` 加入 Fake-IP 跳过列表（fake-ip-filter）。

### 5.2 Ollama 升级后如何维护

Ollama 更新会覆盖 `/Applications/Ollama.app/Contents/Resources/`。升级后只需：
1. 用 `llama-server --version` 查看新版本的 `llama.cpp` commit；
2. 对该 commit 重新应用 `patches/llama-cpp-59b716523-lisuan-vulkan.patch` 并编译 `libggml-vulkan.so`；
3. 按第 3.4 节重新拷入插件并建立 `vulkan/icd.d/lisuan_icd.json` 软链接。

### 5.3 其他 AI 框架与 Metal 后端记录

- **直接可用的 Vulkan 生态**：本方案验证的方法同样适用于 `llama.cpp` CLI / `llama-server`、`whisper.cpp`（Vulkan 后端）、`stable-diffusion.cpp`（Vulkan 后端）以及 `ncnn` 等任何基于 Vulkan Compute 的推理引擎。如需全局免 `VK_ICD_FILENAMES` 发现 7G100，可将 `lisuan_icd.json` 软链至 `/usr/local/share/vulkan/icd.d/lisuan_icd.json`。
- **Metal 后端（`libggml-metal.so`）排查记录**：实验阶段已通过给 `ggml-metal-device.m` 添加 `!has_tensor` 跳过空 `fa_tensor`/`mul_mm_tensor` 库及延迟初始化 `dev->library` 实现 `0.93 s` 发现并成功卸载 25/25 层到 7G100；但在 warmup 编译 `kernel_mul_mv_ext_q5_0_f32_r1_2` 时触发 `libnvmtl_translate.dylib` 报错 `native emitter: unknown SSA value %cond59`。根因已定位在 `nvidia-macos-driver` translator 的 `translator/translator/src/native/emitter/body/reinterpret_pointer.rs`（`emit_pointer_to_local_field_store` 处将 `raw_offsets` 跟踪的 `select` 指针存入局部数组 `alloca [2 x ptr addrspace(1)]` 时无条件调用 `self.value_id()`）。后续若需解锁纯 Metal Compute 的 `ggml-metal` / `whisper.cpp` / 自定义 Metal 4 推理，可直接针对该处补丁修复 translator。
