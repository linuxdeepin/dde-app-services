# DConfig 配置中心概要设计

本设计面向 DTK、DDE 和发行版维护者。基线为 [dtkcore 6.7.57](https://github.com/linuxdeepin/dtkcore/tree/dac2655ba690c0e42183c1f6a0cfffbc76d07336) 和 [dde-app-services 1.0.49](https://github.com/linuxdeepin/dde-app-services/tree/7c3a3480249489109ade33d2ac2f5810385de01d)。接口、状态转换和测试编号见[详细设计](dconfig-detail.zh_CN.md)。

## 1. 业务目标与边界

应用希望在不同进程中共享桌面配置。管理员需要在线刷新策略、确认缓存写入和清理离线用户。已有客户端依赖按应用和 UID 隔离、通用值回退及现有通知顺序。设计把这三类行为分别交给 DTK、系统服务与安装工具。

| 编号 | 目标 | 可观察结果 |
|---|---|---|
| G1 | 写失败可恢复 | 显式同步报告失败，修复目录后无需再次修改值，重新同步并重启可读到新值 |
| G2 | 重载保护用户修改 | 写入后仅修改元数据排版，重载和重启后用户键与全局键都保留 |
| G3 | 用户清理完整 | 无旧连接、回退缓存、延迟任务和引用。保留其他 UID 与全局配置 |
| G4 | 资源身份可区分 | 同名不同应用不会顶替已有对象。断开、重连、修改回收时间不会误删连接 |
| G5 | 刷新成本可控 | 用路径索引比较签名，合并同一资源的重载和写入，失败项下次继续处理 |
| G6 | 客户端行为可解释 | 缺少回退源可返回默认值。只读、数值类型、无效输入和查询错误有明确边界 |

**确认语义。** setValue 和 reset 仍按内存变化发信号。显式 sync 成功表示范围内当前缓存都完成了文件提交，或没有待提交内容。目录故障、进程被强杀和突然断电属于不同失效模式。保留旧 JSON 结构，以单文件替换为提交单位，不承诺跨文件事务、强杀前未提交修改的恢复或突然断电后的目录持久性。

## 2. 系统上下文与构件图

图中实线是调用或数据流，虚线是事件、依赖或激活，圆柱是持久化介质。每一个 Manager 对应一个目标 UID，多个调用者可共享同一对象。

```mermaid
flowchart LR
    A[桌面应用] --> C[DTK DConfig]
    G[生成的配置类与 DSettings] --> C
    C --> B[DBusBackend]
    C --> F[显式 FileBackend]
    E[编辑器与 CLI] --> V[ValueHandler]
    E --> I[ResourceCatalogClient]
    B --> X[系统总线]
    V --> X
    I --> X
    P[包管理器及管理员] --> X
    X --> S[配置服务]
    S -.变化通知.-> X
    F --> L[(应用本地缓存)]
    S --> D[(服务状态目录)]
```

常规 Linux 构建优先用总线。服务不可用时保持可检测的无效状态，不在两个用户目录间隐式迁移。工具可以在 Internal 不可用时回退到本地目录枚举。枚举回退不改变实际读写后端。

```mermaid
flowchart TB
    subgraph Host["dde-dconfig-daemon · Qt 主事件循环"]
        Root["DSGConfigServer · 根接口与重载协调"]
        Cat["DSGConfigCatalog · 安装清单"]
        Reg["RefManager · 调用者引用与回收"]
        M["DSGConfigConn · 权限与 Manager 操作"]
        R["DSGConfigResource · 文件与缓存所有权"]
        W["ConfigSyncRequestCache · 合并与重试"]
        Root --> Cat
        Root --> Reg
        Root --> R
        R --> M
        M -.实际变更.-> R
        R --> W
        W -.到期批次.-> Root
        Reg -.零引用到期.-> Root
    end
    subgraph DTK["libdtk6core"]
        File[DConfigFile]
        Meta[DConfigMeta]
        Cache[DConfigCache]
        File --> Meta
        File --> Cache
    end
    R --> File
    R --> Cache
    Cat --> File
    Meta --> JSON[(meta 与 override)]
    Cache --> Disk[(用户或全局 JSON)]
```

**分工。** DTK 解释文件内容、选择缓存、保证单文件提交与失败保脏。daemon 唯一掌握总线调用者、活动连接、调度和 UID 清理。清单描述安装位置，Manager 的 subpaths 还包括全局和用户缓存目录。两者不能互相替代。保留现有可执行程序和共享库边界，避免新增守护进程或 RPC 层。

## 3. 部署视图

```mermaid
flowchart TB
    subgraph Desktop["Linux 桌面主机"]
        subgraph Clients["用户会话 · 可有多个 UID"]
            App["应用 + DTK Core"]
            Tools["dde-dconfig / 编辑器"]
        end
        subgraph System["系统服务域"]
            Bus["D-Bus system bus 与策略"]
            Unit["systemd 服务单元"]
            Daemon["/usr/bin/dde-dconfig-daemon"]
            Lib["libdtk6core"]
            Bus -.按需激活.-> Unit
            Unit --> Daemon
            Daemon --> Lib
        end
        App --> Bus
        Tools --> Bus
        Trigger["dpkg trigger"] --> Bus
        Daemon --> Bus
        Lib --> Meta[("只读 DSG 数据与 /etc 覆盖")]
        Lib --> State[("StateDirectory / .config")]
        Daemon --> Logs[("日志目录与 journal")]
    end
```

| 部署项 | 约定 |
|---|---|
| 服务 | `org.desktopspec.ConfigManager`，systemd Type=dbus，运行账户 deepin-daemon，状态目录权限 0700 |
| 管理面 | 根对象 `/` 的管理方法沿用 system.d 策略。普通调用者可申请 Manager，目标 UID 与实际调用者分别处理 |
| 数据面 | 动态对象使用 Manager 接口，目录对象 `/Internal` 供工具使用。公开 XML 成功签名保持兼容 |
| 只读输入 | `/usr/share/dsg/configs`、`/var/lib/linglong/entries/share/dsg/configs` 和 `/etc/dsg/configs/overrides` |
| 持久状态 | `${STATE_DIRECTORY}/.config/<uid>` 与 `${STATE_DIRECTORY}/.config/global`。无状态目录变量时保留 XDG 回退 |
| 启动顺序 | 注册总线名称和对象，初始化 DTK 日志，扫描初始签名，进入事件循环。Linux 使用 signalfd 将 SIGTERM 和 SIGINT 交给 Qt 主循环。退出时对剩余缓存做最后一次保存并记录失败 |

保留服务单元中的只读系统目录、私有临时目录、网络和内核限制。构建基线为 Qt 6、DTK 6、C++17。部署文件见 [systemd 单元](../dconfig-center/dde-dconfig-daemon/services/dde-dconfig-daemon.service) 与 [总线策略](../dconfig-center/dde-dconfig-daemon/services/org.desktopspec.ConfigManager.conf)。

## 4. 业务工作流

```mermaid
flowchart TD
    Start([申请配置]) --> Id{身份与路径有效}
    Id -->|否| Denied[返回错误]
    Id -->|是| Load[加载或复用资源并增加引用]
    Load --> Op{操作}
    Op -->|读取| Read[校验权限并选择有效值]
    Op -->|写入或重置| Allow{允许且有变化}
    Allow -->|是| Change[更改缓存并登记写任务]
    Change --> Signal[通知订阅者]
    Change --> Save{批处理或显式同步}
    Save -->|成功| Done[完成文件替换]
    Save -->|失败| Retry[保留缓存并延迟重试]
    Retry --> Save
    Allow -->|拒绝或无变化| Finish[拒绝返回错误或保持原值]
    Op -->|释放或断连| Refs{还有引用}
    Refs -->|有| Keep[继续共享]
    Refs -->|无| Delay[延迟回收或立即回收]
    Delay --> Final{写入完成}
    Final -->|是| Drop[释放无主资源]
    Final -->|否| Retry
```

**清理用户是独立操作。** 删除请求撤销指定用户的引用和待写任务，丢弃该用户内存值，再删除目录。失败时报告管理员，并在进程内阻止该 UID 读取残余状态直至重试成功。全局配置和其他用户的任务不能被一起取消。

## 5. 质量目标与演进

- 正确性优先验证 G1–G3。对照正常写入、重载、持续故障及恢复后重试，对每组执行全新服务进程和客户端读回。保持现有默认状态与子路径通知时机。
- 每一批只在主事件循环中串行访问 DTK 对象，保留批量上限。签名差异计算目标为期望线性时间。使用 1k、5k、10k 文件分别测量扫描和比对。热申请 p95 相对基线回退超过 5% 时暂停推广。
- 记录操作、错误类别、失败项数和重试结果。授权依据只取总线凭据。禁止把完整进程参数或原始配置值作为新增诊断字段。
- 若目录扫描仍是主要瓶颈，可把不可变签名采集放到工作线程，按代次接收结果。并行写入、跨进程文件合并、批量读取协议、崩溃恢复日志以及全量公开 API 更改需要另行设计，当前接口没有提供这些保证。

## 6. 升级与回退

1. 先部署带原子提交和失败保脏的 [DTK Core 修复](https://github.com/linuxdeepin/dtkcore/pull/613)，再重启加载该库的服务。旧库遇到失败会丢失脏标记，新 daemon 无法仅凭 bool 成功回复识别这种情况。
2. 部署 daemon 及匹配的工具，保持安装目录、状态布局和服务名不变。验证当前发行版的 D-Bus 策略和客户端激活。升级前备份测试状态，不对真实用户执行删除测试。
3. 以新旧客户端分别执行详细设计中的验收矩阵。出现误删、串用户、已确认值丢失或路径顶替时停止升级。回退前先确认待写数据已保存，必要时保留进程与现场。优先回退 daemon 并保留已修复的 DTK。软件降级无法恢复管理员已删除的数据。
