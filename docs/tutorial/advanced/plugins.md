# 插件安装与管理

OBS for Android 支持通过 **`.obsplugin`** 扩展包安装第三方原生插件（如自定义视频滤镜、来源、转场、输出或带自定义面板的扩展工具），配套官方 [插件目录站](https://keee7.github.io/OBS-for-Android-Plugins/?lang=zh) 提供自动 ABI 验包与版本筛选，应用内则提供静态安全校验、版本回滚与启动崩溃自动恢复机制。

## 1. 四种扩展方式一览

在动手安装前，可以先按需求区分 OBS for Android 支持的四类扩展：

| 扩展方式 | 管理入口 | 适用场景 |
| --- | --- | --- |
| **第三方插件（`.obsplugin`）** | `☰` → **工具(T) → 插件管理器** | 安装社区或开发者编译的 Android 原生插件（滤镜、来源、自定义面板等） |
| **内置可选模块** | `☰` → **工具(T) → 插件管理器** | 按需启停随 APK 打包的 5 个 Android 原生采集模块，用于故障排查 |
| **NDI® 运行库（`libndi.so`）** | `☰` → **工具(T) → NDI® 设置…** | 局域网音视频收发，需单独导入官方 NDI SDK（见 [NDI® 文档](./ndi-and-recipes.md)） |
| **Lua 脚本（`.lua`）** | `☰` → **工具(T) → 脚本** | 倒计时、时钟、快捷自动化等轻量脚本，直接加载即可，无需编译打包 |

> [!IMPORTANT]
> 桌面端 OBS 插件（Windows `.dll`、macOS `.plugin`、Linux `.so`）**无法**在 Android 上直接安装。第三方插件必须使用 **OBS for Android Plugin SDK** 面向 `arm64-v8a` 编译并打包为 `.obsplugin`（或 `.zip`）格式。

## 2. 获取、安装与升级第三方插件

### 方式一：在应用内插件目录直接安装与更新（推荐）

OBS 内置了官方插件目录客户端，无需手动下载文件即可完成检索、安装与升级：

1. 在主界面控制区点击 `☰` → **工具(T) → 插件管理器**。
2. 切换到左侧的 **浏览** 标签页，即可拉取官方 [插件目录站](https://keee7.github.io/OBS-for-Android-Plugins/?lang=zh) 的最新索引，自动筛选与当前设备 ABI / Qt 兼容的插件（包含 `obs-multi-rtmp`、`move-transition`、`source-record`、`obs-shaderfilter` 等）。
3. 点击插件右侧的 **详情** 查看介绍、验证状态（真机验证 / 静态校验）与更新说明，或直接点击 **下载安装**；下载过程仅允许 HTTPS 且强制比对目录记录的 SHA-256 摘要，校验通过后弹出安装确认框。

![插件管理器应用内浏览与在线插件目录](../images/fig18-plugin-discover.webp)

4. 后续升级时，切换到左侧的 **更新** 标签页并点击 **检查更新**，即可一键下载安装已安装插件的新版本或新构建（离线或网络异常时会自动回退展示上次缓存的目录信息；也可点击 **网页目录** 在浏览器中打开完整目录站与移植进度页）。

![插件管理器在线更新检测与一键升级](../images/fig19-plugin-updates.webp)

### 方式二：在插件管理器中手动导入

如果从 GitHub Releases 或开发者处手动获取了 `.obsplugin`（或 `.zip`）安装包：

1. 在主界面控制区点击 `☰` → **工具(T) → 插件管理器**。
2. 在 **已安装** 页面顶部的 **第三方插件** 栏中，点击 **导入插件**。
3. 在系统文件选择器中选中 `.obsplugin`（或 `.zip`）文件。

### 方式三：直接用 OBS 打开 `.obsplugin` 文件

在手机的文件管理、浏览器下载列表或聊天应用中，直接点击 `.obsplugin` 文件并选择使用 **OBS Studio** 打开（无论 OBS 是否正在运行，均会直接调起安装确认弹窗）。

### 校验与确认安装

为保证安全，OBS 会在加载任何插件代码前完成静态检查（校验 CPU 架构、16 KB 页对齐、ABI / Qt 兼容性、合法依赖与包体积限制：压缩包 ≤ 64 MB，解压后 ≤ 128 MB）。

校验通过后会弹出确认窗口，显示：
* **名称与版本**（升级同名插件时会标注 `旧版本 → 新版本`）
* **作者、项目来源与安装包 SHA-256 校验值**（如新包插件 ID 与已安装版本不一致，会显示红色警示）

核对无误后点击 **安装**（或 **升级**），重启 OBS 即可生效。

> [!CAUTION]
> 第三方插件会与 OBS 运行在同一进程中，拥有与主程序相同的权限。请**仅从可信作者或官方发布渠道**获取 `.obsplugin` 安装包，并在确认弹窗中核对来源与 SHA-256 摘要。

## 3. 管理已安装插件

打开 `☰` → **工具(T) → 插件管理器**，可以在同一页面管理第三方插件与内置可选模块：

![插件管理器已安装页面：第三方插件与内置可选模块](../images/fig17-plugin-manager.webp)

* **启用 / 禁用**：在「已安装」列表中拨动对应模块开关，点击 **保存** 并重启 OBS 生效。
* **版本回滚**：升级第三方插件后，OBS 会自动保留上一个可正常运行的兼容版本。如果新版使用异常，直接点击该插件右侧的 **回滚至 x.y.z**，保存并重启即可退回旧版。
* **卸载插件**：点击第三方插件右侧的垃圾桶图标（**卸载**）并确认，重启后彻底移除。
* **内置可选模块排查**：列表中同时包含 `android-audio`、`android-camera`、`android-capture`、`android-screen` 与 `nikon-source` 5 个原生采集模块；怀疑某个硬件采集模块存在冲突时，可在此单独关闭排查。

### 插件类型与升级兼容性

OBS for Android 区分两类第三方插件：

* **纯 C 核心插件（`pure-c`）**：提供音视频来源、滤镜、转场、输出或推流服务等，不依赖 Qt 界面库，跨 OBS 更新的兼容性最好。
* **Qt 界面插件（`qt-ui`）**：除核心功能外，还可注册自定义停靠面板（Dock）、工具菜单项与独立配置窗口。
  * 在**手机紧凑模式**下，插件新增的停靠面板会自动收纳到右侧面板标签页中，避免挤压中央画布。
  * 当 OBS 升级了 Qt 次版本时，旧版 `qt-ui` 插件会自动暂停并显示黄色兼容提示标签，**不会引发闪退，也不会清除插件配置**；导入适配新版 Qt 的插件包后即可无缝恢复。

## 4. 启动崩溃自动恢复与安全模式

如果不小心安装了异常插件导致启动闪退，无需卸载重装 OBS，内置的保护机制会确保主程序始终可以打开：

### 自动恢复机制

* **单插件加载崩溃**：下次启动时，OBS 会自动将该插件回滚至上一个可用版本（如无旧版则自动禁用），并在进入主界面后弹出「插件启动恢复」提示。
* **初始化阶段异常退出**：若在插件生效或场景初始化阶段发生异常，OBS 会自动回滚至上一个健康的插件配置。
* **连续启动失败**：检测到连续多次异常后，OBS 自动进入**安全模式**并暂停所有第三方插件。

### 手动进入与退出安全模式

安全模式下会暂时禁用所有第三方插件、Lua 脚本与 WebSocket 服务，方便快速排查问题：

* **应用内进入**：点击 `☰` → **帮助(H) → 以安全模式重启**。
* **桌面图标进入（主界面打不开时推荐）**：在手机桌面**长按 OBS Studio 图标 → 安全模式**，可直接以安全模式启动。
* **退出安全模式**：排查完成并处理问题插件后，点击 `☰` → **帮助(H)** 选择以正常模式重启，或彻底退出后正常打开 OBS 即可。

## 5. 常见安装报错速查

| 提示信息 | 原因说明 | 处理方式 |
| --- | --- | --- |
| **未找到 `arm64-v8a` `.so` / 不支持的 CPU 架构** | 安装包不是 Android 64 位插件（例如误选了桌面端插件包）。 | 获取专为 Android `arm64-v8a` 构建的 `.obsplugin` 安装包。 |
| **缺少 `.note.obs.android.abi` 段 / 未按 16 KB 页对齐** | 插件未使用 OBS for Android Plugin SDK 构建，或链接时未启用 16 KB 页对齐。 | 联系插件作者使用最新 Android Plugin SDK 重新编译打包。 |
| **ABI 不匹配 / Qt 版本不兼容** | 插件构建所针对的 OBS ABI 或 Qt 次版本与当前 APK 不一致。 | 更新 OBS 或下载对应当前 OBS 版本的插件包。 |
| **不允许携带额外的私有 `.so` / 禁止的动态库或 Qt 私有 API** | 插件携带了额外动态库或调用了受限符号，未通过安全白名单校验。 | 需插件作者将第三方依赖静态链接，并仅调用公开 API 后重新发布。 |
| **归档超过大小或条目限制** | 插件包超过 64 MB（或解压后超过 128 MB / 1024 个文件）。 | 确认未选错无关压缩包，或请作者精简插件附带资源。 |

## 6. 插件开发者与目录提交

如果你希望为 OBS for Android 开发、移植插件或将已发布插件收录至目录站，可参考以下资源：

* **示例插件**：[`examples/android-sample-tint-filter`](https://github.com/Keee7/OBS-for-Android/tree/main/examples/android-sample-tint-filter)（含 GLES `.effect` 着色器与 `data/manifest.json` 模板）
* **ABI 与允许符号契约**：[`scripts/android-plugin-abi.json`](https://github.com/Keee7/OBS-for-Android/blob/main/scripts/android-plugin-abi.json)
* **SDK 导出与打包脚本**：[`scripts/export-android-plugin-sdk.py`](https://github.com/Keee7/OBS-for-Android/blob/main/scripts/export-android-plugin-sdk.py) 与 [`scripts/pack-obsplugin.py`](https://github.com/Keee7/OBS-for-Android/blob/main/scripts/pack-obsplugin.py)
* **提交至插件目录站**：前往 [`Keee7/OBS-for-Android-Plugins`](https://github.com/Keee7/OBS-for-Android-Plugins)（参阅 [提交指南](https://github.com/Keee7/OBS-for-Android-Plugins/blob/main/CONTRIBUTING.md)）发起 Pull Request，CI 会自动复核包结构、ABI 契约与宿主符号兼容性，合并后自动上架目录站；也可通过仓库 Issue 提交新插件移植需求。
