# NickelWarmth v0.4

Kobo Clara BW（固件 4.46.x）：阅读界面里，在屏幕**右边缘**上下滑动调节背光色温（冷暖）。
向上滑 = 更暖，向下滑 = 更冷；顶部章节标题处临时显示 `Warmth: NN%`，和左边缘亮度滑动的提示位置一致。

状态：**未在真机上测试过的第一版**。逻辑已在电脑上做过单元测试和 Qt 模拟，但 Nickel 的真实行为只能到真机上确认。

## 它怎么工作

* 只“旁观”触摸事件（Qt 事件过滤器），不拦截任何触摸。
* 右边缘 110 px 宽的竖条内、从书页上开始、以竖向为主的滑动，才算一次“色温手势”。
* 色温通过 Nickel 自带的 `FrontLight::setTemperature()` 设置（Nickel 的睡前模式用的就是同一个函数）。
* Nickel 对这种滑动本来会弹出阅读菜单（`ReadingView::processSwipe`）。该函数会先问一句
  `BrightnessEventFilter::isBrightnessGestureStarted()`；本插件只挂钩这一个查询，在色温手势进行中回答“是”，菜单就不弹。
* 提示文字借用 Nickel 自己的“亮度提示”信号显示，松手约 1 秒后用它自己的 `timeout()` 信号恢复章节标题。

## 安全设计

* **运行中不向用户分区（/mnt/onboard）写任何文件**：没有日志文件、没有配置、没有守护文件。诊断信息只进 syslog。
* NickelHook 的 failsafe：启动后 30 秒内崩溃，下次开机自动不加载本插件。
* 所有对 libnickel 的符号查找都是“可选”的；固件不匹配时插件什么都不做，也不会触发 NickelHook 的失败日志（那个日志会写到用户分区）。
* 卸载：在 KOBOeReader 根目录新建一个空文件 `nickelwarmth_uninstall`，重启。

## 已知限制

* Nickel 保存的 `ColorSetting` 不会被更新（它只在 Nickel 自己的亮度面板关闭时写入），所以滑出来的色温重启后不会保留。
* 第一次滑动之前，如果找不到 Nickel 的提示对象，色温仍会变化，但不显示 `Warmth` 文字（日志里会有一行说明）。
* 如果 Nickel 在我们识别出手势之前就已经判定为“滑动”，菜单仍可能弹出。真机测试的第一件事就是确认这点。

## 构建

GitHub Actions（`.github/workflows/build.yml`）用 NickelTC docker 镜像构建，产物是 `KoboRoot.tgz`。
`NickelHook/` 是固定版本的拷贝（见 `PINNED_COMMIT.txt`）。
