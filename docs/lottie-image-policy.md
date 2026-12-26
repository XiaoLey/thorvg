# Lottie 自适应内嵌图片策略（1.2.0.10）

## 实际接口

接口位于 <thorvg_lottie.h>，是 LottieAnimation 的实例级可选策略。默认不启用；
未调用 imagePolicy() 的 SVG、PNG、JPEG、字体、表达式及 Lottie 行为继续走原路径。

    struct LottieAnimation {
        enum class ImageQuality : uint8_t { Preview, Exact };
        enum class ImageIssue : uint8_t {
            None, CacheHit, Degraded, Corrupt, BudgetExceeded,
            Cancelled, DeviceLimit, Unsupported
        };
        struct ImagePolicy;
        struct ImageReport;

        Result imagePolicy(const ImagePolicy& policy) noexcept;
        Result imageResult() const noexcept;
        uint32_t imageReports() const noexcept;
        bool imageReport(uint32_t index, ImageReport& out) const noexcept;
    };

ImagePolicy 的字段和默认值：

| 字段 | 含义 |
| --- | --- |
| width, height | 最终物理画布，已经包含 DPR；必须为正 |
| quality = Exact | Exact 预算不足即失败；Preview 可降采样并报告 Degraded |
| imageBudget = 256 MiB | 单个资源实际解码区域（含块重叠）的字节上限 |
| totalBudget = 256 MiB | 此动画实例常驻 CPU 解码纹理总字节上限 |
| deviceBudget = 256 MiB | 此实例可供上传的 CPU 纹理总字节上限，用于约束 GPU 常驻量 |
| temporaryBudget = 16 MiB | 一次解码的压缩副本、行缓冲、累加器和分块暂存上限 |
| maxTextureSize = 16384 | 单张纹理最大边长；0 仍表示 16384。GL 调用方从上下文查询后填入 |
| enabled = true | false 清空本策略缓存与报告并恢复旧路径 |
| transform = 单位矩阵 | 根画布缩放之后追加的仿射物理变换，例如额外缩放、旋转、平移 |
| visible = 全零 | 可选物理像素裁剪；非零时必须是画布内的正矩形 |

ImageReport 包含资源 asset、layer、frame、理想 requestedWidth/Height、实际
decodedWidth/Height、实际覆盖区域 regionX/Y/Width/Height、纹理列块数
columns/rows、bytes、temporaryPeak、issue。缓存命中为 CacheHit 且
temporaryPeak 为 0。损坏流返回 Corrupt，未覆盖格式返回 Unsupported，预算返回
BudgetExceeded。imageResult() 把未完成汇总为对应的 Result；Degraded 和 CacheHit
仍返回 Success。Canvas::update() 不传递单个图片的错误，应在 update/sync 后查报告。

## 调用示例

    #include <thorvg_lottie.h>

    auto animation = std::unique_ptr<tvg::LottieAnimation>(tvg::LottieAnimation::gen());
    auto* picture = animation->picture();

    tvg::LottieAnimation::ImagePolicy policy;
    policy.width = 1600;           // 物理宽度，DPR 已乘入
    policy.height = 880;
    policy.quality = tvg::LottieAnimation::ImageQuality::Exact;
    // 以下是默认值，可按进程/设备预算收紧。
    policy.imageBudget = 256ull << 20;
    policy.totalBudget = 256ull << 20;
    policy.deviceBudget = 256ull << 20;
    policy.temporaryBudget = 16ull << 20;
    policy.maxTextureSize = 16384;
    // GL 调用方可先 glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit) 再赋给此处。
    auto result = animation->imagePolicy(policy);
    if (result != tvg::Result::Success) return report(result);

    result = picture->load(bytes.data(), uint32_t(bytes.size()), "lot", nullptr, true);
    if (result != tvg::Result::Success) return report(result);
    picture->size(float(policy.width), float(policy.height));
    canvas->add(picture);

    animation->frame(0);           // 首帧 0 可能按原语义返回 InsufficientCondition
    canvas->update();
    canvas->draw(true);
    canvas->sync();

    if (animation->imageResult() != tvg::Result::Success) return report(animation->imageResult());
    for (uint32_t i = 0; i < animation->imageReports(); ++i) {
        tvg::LottieAnimation::ImageReport info;
        if (animation->imageReport(i, info)) log(info);
    }

    // 暂停在同一帧切换物理目标：策略和 picture 尺寸都更新，无需先换帧。
    policy.width = 3840; policy.height = 2112;
    if (animation->imagePolicy(policy) != tvg::Result::Success) return report();
    picture->size(3840, 2112);
    canvas->remove(picture);
    retarget_canvas(3840, 2112);
    canvas->add(picture);
    canvas->update(); canvas->draw(true); canvas->sync();

策略只使用压缩原件、图层求值和变换，不修改资源宽度、锚点、裁剪或父链。
当前实现覆盖内嵌静态 PNG（标准颜色类型/位深，非 Adam7）及内嵌 JPEG；外部
resolver/文件路径在策略启用时明确报 Unsupported，不新增路径回退或网络能力。
跨动画实例不共享缓存；同一实例内同内容、逻辑尺寸、解析上下文和密度可共享。
键使用两份 64 位内容哈希、压缩长度及逻辑尺寸，不用资源编号、路径、帧号或指针。

## 1.2.0.10 的行为

- 重复设置等价的策略时，库先等待已提交的任务，再核对全部参数。若当前帧只有已成功求值的图片层且没有待处理变更，可复用正在显示的画面。此时报告为 CacheHit，temporaryPeak 为 0。表达式、外部解析器、补间、蒙版、效果、失败和降级等情况仍按正常流程重新求值。保留副本导致内存不足时，释放最后一个副本后可以用相同策略重试。
- GL 程序在所属上下文首次使用时创建。正常切换前需完成同步并保留原上下文，重绑完成后再销毁。若上下文已丢失，更新、绘制或同步会返回错误。丢弃旧画布与关联动画，在新上下文重建。清理无法再绑定的上下文时仅释放主机持有的对象，避免在其他上下文使用旧对象名。
- 位图加载在领取请求、处理解码行、生成分块描述和交付前检查内部取消标记。取消不会把半张图加入缓存。已经提交的 GPU 工作仍须按设备生命周期处理。

- CPU 双线性采样同时计算四个通道，保持横纵两次独立四舍五入。四个相邻像素完全相同时直接返回该值。

- 新策略在下次画布更新时生效。暂停时切换可见区、质量或预算后，检查本次 imageResult()。查询会等待已提交的任务完成，不会启动下一次更新。
- Exact 与 Preview 的正常命中均要求横纵网格一致。降低预算后不能复用超限的旧资源。恢复后可在原帧重试。Preview 降档始终报告 Degraded。
- CPU 直接访问共享行，GL 上传带步长的分块视图。块边共享一个纹素，半开所有权区只合成一次。bytes 按包含重叠的纹理字节计，CPU 共享行实际所需的像素字节可更小。无需另存一份整区中转图。
- 边长 1 或 2 仅允许单张纹理能容纳的请求。超过 65,536 块时，在分配描述符前返回 DeviceLimit，限制单图元数据和绘制任务数量。预算按动画实例计，驱动和进程峰值需另测。
- 普通图层裁剪预留滤波边。静态高斯模糊、投影和 Box Blur2 采用保守外扩。动态效果、蒙版源及影响范围不明的预合成可能需要完整的目标密度区域，预算不足时明确失败。
- cancelExpressions() 用于中断待执行的表达式。它不能作为任意阶段的图像取消接口。行解码检查内部取消位，已提交的设备命令需等待画布同步。切换 GL 上下文时保持原上下文有效，直到重绑完成。不同画布使用独立动画。
- 启用 Meson 测试、CPU、PNG、Lottie 和线程支持可运行 test/src/testLottieImages.cpp。三个进程各使用 0、1、2 个工作线程。在 Windows 同时编入 GL 时还验证 WGL 读回、跨上下文重绑和分块。测试从 test/res/adaptive 读取合成输入。

## 1.2.0.6 历史测量（Release /MD，MSVC 14.44，同机 RTX 5090）

以下为旧版本记录。1.2.0.7 已修正网格命中、采样中心、分块接缝和单工作线程嵌套等待。

样本为原件“行李转盘·缓缓兜住归途”，把 dotLottie 包内的带权资源封装成 ThorVG
可读的内存 Lottie。1600×880 CPU 首帧包含三张独立纹理首次解码；后续帧仅按当前
求值结果更新几何。

| 项目 | 旧解码路径 | 自适应策略 |
| --- | ---: | ---: |
| 1600×880 CPU 首帧 | 544 ms | 1006 ms |
| 1600×880 CPU 进程峰值工作集 | 约 377 MiB | 20.65 MiB |
| 150 个连续帧（不含首帧） | 未作为对比项 | 1097.9 ms，平均 7.319 ms，最大 8.34 ms |
| CPU 151 帧校验 | — | 151 个不同帧摘要，错误 0 |
| GL 151 帧含逐帧读回 | — | 129.77 ms，平均 0.865 ms，最大 1.61 ms，错误 0 |

CPU 的 151 帧循环及末→中→首→中→末回查摘要均与各自首次渲染一致。GL 同样
151 个不同摘要、glerr=0，回查一致；GL 历史未对 GPU 异步命令做独立分区计时，
上表包含 glReadPixels 强制完成，不包含驱动上报的显存计数器。

| 物理画布 | 背景请求密度 | 实测 CPU 首帧 | 进程峰值工作集 |
| --- | --- | ---: | ---: |
| 160×88 | 131×90 | 约 0.94 s | 9.54 MiB |
| 1600×880 | 1306×898 | 约 1.01 s | 20.65 MiB |
| 3840×2112 | 3134×2155 | 约 1.13 s | 68.36 MiB |
| 7680×4224 | 6267×4310 | 约 1.48 s | 248.76 MiB |

工作集含调用方输出画布（7680×4224 的输出缓冲本身约 123.75 MiB），不等价于
GPU 显存或解码库内部未暴露的峰值。报告中的背景解码 6267×4310 为 106,037,640
字节，临时缓冲约 1.54 MB（压缩副本约 0.88 MB、行/累加工作区、固定通配余量）。
新路径没有分配 10880×7481×4 的 RGBA 缓冲；CPU 与 GL 共同使用解码后的预乘
ABGR8888 样本。策略报告 bytes/temporaryPeak 为预算计量，不是显存计数器。

GL 强制 maxTextureSize=64 时，160×88 背景分为 3×2 块，单次解码后切片；分块与
单纹理 GL 输出最大差 1/255，CPU 分块与单纹理摘要一致。慢路径是首次 PNG
inflate（样本背景源解压量约 325 MB）；缩略图变小不会复用不覆盖的裁剪区域，
覆盖充分且密度相同则命中缓存。JPEG 保持原解码器逐行计算量，只去掉了整图
RGBA 常驻；其内部解码器预留按固定项加宽度估算，Devices/驱动实际显存仍需在
目标设备上结合系统计数器验收。策略路径在工作线程内同步解码，无嵌套等待；
旧路径（策略禁用）保持原状，包括其一个工作线程时的既有嵌套任务限制。
