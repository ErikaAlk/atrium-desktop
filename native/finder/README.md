# Atrium 访达

Atrium 访达是单独运行的 GPL-3.0 文件管理器。文件浏览、搜索、标签页和四种视图源于 renzyxx 的 WacOS。使用的上游提交为 [0afb96a](https://github.com/renzyxx/WacOS/tree/0afb96a69ae2fd130621de41a74f1880aa1a9271)，该快照的许可证保存在本目录。

2026 年 11 月的 Atrium 修改包括简体中文排版、Golden Gate 工具栏与彩色侧栏、Atrium 玻璃渲染、模块开关和当前用户的文件夹关联。设置中心的“系统 → 访达”提供启动、设置默认和还原按钮。还原时分别恢复普通文件夹和磁盘原先使用的默认程序。

发行目录内的 source.zip 包含此构建使用的源码、着色器与构建定义。使用 Visual Studio x64 开发环境、Windows SDK、CMake 和 Ninja，在解压根目录执行：

~~~powershell
cmake --preset win-x64-ninja -S native -B build -DCMAKE_BUILD_TYPE=Release -DATRIUM_DEVELOPMENT=OFF
cmake --build build --target atrium_finder
~~~

完整程序按 GPL-3.0 分发。Atrium 原有代码保留根目录 MIT 许可证。

文件夹及其特殊目录图标直接复用 build 56 附带的 [MacTahoe 图标主题](https://github.com/vinceliuice/MacTahoe-icon-theme) PNG，由 vinceliuice 制作，采用 GPL-3.0 许可证。
