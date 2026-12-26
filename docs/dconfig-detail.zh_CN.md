# DConfig 配置中心详细设计

与[概要设计](dconfig-overview.zh_CN.md)配套。源文件路径以 `dtkcore/src` 与 `dde-app-services/dconfig-center/dde-dconfig-daemon` 为根。图中的虚线表示通知、回复或非拥有关系。

## 1. 运行模型和对象关系

所有 D-Bus 槽、定时器及 DTK 文件操作在服务主线程串行执行。一次提交直接得到结果，执行期间不启动嵌套事件循环。该约束允许按键确认批次，避免在异步写线程共享可变缓存。未来若引入后台写入，必须先提供不可变快照，按 UID 代次和缓存修订号核对结果，每个缓存只允许一次在途提交。

```mermaid
classDiagram
    class DSGConfigServer {
        acquireManagerV2()
        sync()
        update()
        reload()
        removeUserData()
    }
    class DSGConfigResource {
        load()
        createConn()
        reparse()
        save()
        removeConn()
        discardUser()
    }
    class DSGConfigConn {
        value()
        setValue()
        reset()
        release()
    }
    class RefManager {
        refResource()
        derefResource()
        releaseService()
        discardUser()
    }
    class ConfigSyncRequestCache {
        pushRequest()
        retry()
        discardUser()
    }
    DSGConfigServer "1" *-- "1" RefManager
    DSGConfigServer "1" *-- "1" ConfigSyncRequestCache
    DSGConfigServer "1" *-- "*" DSGConfigResource
    DSGConfigResource "1" *-- "*" DSGConfigConn
    DSGConfigResource "1" *-- "*" DConfigFile
    DSGConfigResource "1" *-- "*" DConfigCache : user
    DConfigFile "1" *-- "1" DConfigMeta
    DConfigFile "1" *-- "1" DConfigCache : global
    DSGConfigResource ..> ConfigSyncRequestCache
    DSGConfigConn ..> DSGConfigResource
```

| 状态 | 标识及持有者 | 约束 |
|---|---|---|
| 资源组 | Server 的 `(name, subpath)` | 相同资源名的不同子路径独立，重载需要考虑继承 |
| 文件 | Resource 的 `(appId, name, subpath)` | 空应用使用内部保留段 `_`。只按完整段识别 |
| 用户缓存、Manager | Resource 的文件键加 uid | 回退缓存可以没有 Manager。用户枚举清理必须单独查缓存表 |
| 引用 | RefManager 的 `(service, ConnKey)` | 每次申请增加一次。显式释放只减本人一份，断连清除该服务所有引用 |
| 写请求 | `u-` 加连接键或 `g-` 加文件键 | 仅用户键带 UID。不可按字符串尾部直接删除所有同号任务 |
| 对象路径 | QtDBus 注册表 | 兼容已有字符替换，注册冲突返回失败。注销时校验当前对象所有权 |
| 重载基线 | Server 的绝对路径到 size、ctime 的映射 | 失败的文件在下一轮仍需重试。候选对象未通过加载前保留旧对象 |

## 2. 申请、授权与取值

```mermaid
sequenceDiagram
    participant C as 调用者
    participant S as Server
    participant R as Resource
    participant M as Manager
    participant D as DTK
    C->>S: acquireManager 或 V2
    S->>S: 解析 UID、校验账户和资源身份
    S->>R: 加载或复用文件、用户缓存
    R->>D: load(localPrefix)
    R->>M: 首次导出对象
    S->>S: 增加引用并监视调用者
    S-->>C: 对象路径
    M-->>C: 异步初始子路径通知
    C->>M: value(key)
    M->>M: 检查键和调用者权限
    M->>D: 查询适用的缓存与默认值
    M-->>C: variant 或 D-Bus 错误
```

- V1 的调用者 UID 查询失败时拒绝，不把默认整数当作 root。V2 允许指定目标 UID。读写值时沿用 UserPublic、同 UID 或 root 的判定。进程名和用户名只供诊断，缺失时以数值标识替代。
- 资源名非空，应用与资源名均为单段。根子路径统一为空，嵌套路径以斜杠开头，拒绝歧义段。映射到同一对象路径的第二次不同身份申请不得注销旧对象。
- 按当前缓存、同 UID 通用缓存、当前文件值、通用文件值顺序查询。通用元数据存在但加载失败时跳过该源。isDefaultValue 保留本层缓存定义。FileBackend 缺少通用对象时返回调用者提供的 fallback。
- DTK 使用元数据的 readwrite 约束和 serial 检查。对只读键执行 setValue 或 reset 时返回 AccessDenied，DTK 也拒绝直接写入。空缓存的 reset 不产生额外通知。非法 magic 或不兼容版本的覆盖文件只影响当前文件，后续合法文件仍按顺序应用。以 double 声明的键从 JSON 加载整数形态缓存时恢复 double，其他数值类型维持原样。

## 3. 写调度与文件提交

```mermaid
stateDiagram-v2
    [*] --> Clean
    Clean --> Pending: 首次实际修改
    Pending --> Pending: 同一缓存合并
    Pending --> Saving: 到期或显式同步
    Saving --> Clean: 提交成功
    Saving --> Retry: 创建或写入或替换失败
    Retry --> Saving: 重试到期或显式同步
    Retry --> Retry: 更新值并保留重试
    Pending --> Discarded: 删除目标用户
    Retry --> Discarded: 删除目标用户
    Discarded --> [*]
```

**生产者。** Conn 把实际写操作和 valueChanged 订阅事件区分开。缓存实际改变才申请保存，转发通知不会引发额外写入。Global 更新只登记文件键，通知该文件的各 UID。通用用户键只向同 UID 的关联应用转发。既有值与覆盖状态变化都需要考虑。

**调度。** `ConfigSyncRequestCache` 对首次变更设定默认 3 秒等待，按截止时间取最多 20 项。重复写不推迟截止时间。到期批次在同线程交给 Server，缺少目标的过期项丢弃。首次定时提交失败后按键重试，默认等待依次为 3、6、12、24、30 秒，后续保持 30 秒。成功清空重试状态。同一截止时间按入队序号处理。仍有到期项时用零延迟定时器让出本轮事件循环。显式 sync 绕过等待，仍保留已排定的子路径检查时机。空闲资源在保存失败时保留缓存，恢复后释放。进程退出只能做最后尝试，失败记录日志。

```mermaid
sequenceDiagram
    participant A as 管理员
    participant S as Server
    participant R as Resource
    participant C as DTK Cache
    participant F as 文件系统
    A->>S: sync(path)
    S->>R: save(appId)
    loop 全局及该文件所有用户缓存
        R->>C: save(prefix)
        alt 存在修改
            C->>F: QSaveFile 写入同目录临时文件
            C->>F: 校验写入并 commit
            F-->>C: 成功或失败
        end
        C-->>R: bool
    end
    alt 全部成功
        S-->>A: 空成功回复
    else 至少一个失败
        R->>R: 保留失败任务
        S-->>A: org.freedesktop.DBus.Error.Failed
    end
```

**原子提交。** `DConfigCacheImpl::save` 先验证目录及边界，沿用 magic、version 和 contents。关闭直接写回退。完整写入并满足请求的 flush 后调用 commit。任何失败保留 cacheChanged，只有成功才清脏。文件拷贝保留全局缓存内容、前缀与脏标记。候选副本在发布之前没有独立调度权，发布后旧文件随作用域结束销毁，禁止两个副本交错写入。

## 4. 热重载和缓存修复

```mermaid
flowchart TD
    A[初始化或 reload] --> B[遍历去重后的根目录]
    B --> C[按绝对路径比较新旧签名]
    C --> D{有差异或失败项}
    D -->|否| E[检查子路径变化]
    D -->|是| F[从元数据名及覆盖目录计算候选资源]
    F --> G[按活动资源去重]
    G --> H[复制文件并按原前缀加载新元数据]
    H --> I{加载成功}
    I -->|否| J[保留旧对象与重试信息]
    I -->|是| K[修复用户缓存和候选全局缓存]
    K --> L[替换文件并通知变化]
    J --> M[继续其余资源]
    L --> M
    M --> E
```

1. DataDir 的 configs 根递归包含 overrides，不再单独扫描同一子树。另扫本地前缀下的 etc 覆盖目录。令 N 与 M 为前后两次文件数，哈希比较平均 O(N+M)，额外空间 O(N+M)。遍历新表时统计旧表中匹配的项目，存在删除才再次走访旧表。候选选择和解析开销另计。
2. 文件名匹配需包含使用父目录元数据的活动子路径。覆盖路径中 `overrides/prefs/a/o.json` 既可能指通用 prefs 的子路径 a，又可能指应用 prefs 的资源 a。保守选择可能的资源名并交由 DTK 判断匹配，避免依赖单个正则捕获结果。
3. 新元数据用 `load(m_localPrefix)`。对新旧键并集比较，清理删除、权限收紧和作用域切换的旧覆盖。修复的是将要发布的全局缓存。修补产生的持久化请求独立于 valueChanged。同名活动资源会按应用逐一重新解析，候选过宽时会增加解析开销。任一候选失败时保留对应的路径集合，其他资源继续处理。无变化的 reload 也处理缓存目录产生的子路径变化。
4. 目录信号、子路径信号和值信号分别处理。普通用户批次只检查其 Manager，含全局键的批次刷新所有连接。先保证原有祖先路径通知时序。

## 5. 回收与删除

```mermaid
flowchart LR
    A[引用归零] --> B{延迟大于零}
    B -->|是| C[记录单调时间并启动定时器]
    C -->|重新申请| D[取消计时并加引用]
    C -->|调整延迟| E[按已过时间重算剩余时间]
    E -->|到期| F[再次确认零引用]
    E -->|未到期| C
    C -->|超时| F
    B -->|否| F
    F --> G[注销 Manager 并尝试保存]
    G -->|成功| H[释放缓存与空资源]
    G -->|失败| I[保留待写数据供重试]
```

改变延迟时按 `max(0, 新延迟 − 自零引用起已过时间)` 重算，不重置起算点。每个延迟回调都应可取消。服务销毁时释放所有活动计时器，断连与主动释放不能重复计数。

```mermaid
sequenceDiagram
    participant A as 管理员
    participant S as Server
    participant R as RefManager
    participant W as 写队列
    participant D as Resource
    participant F as 文件系统
    A->>S: removeUserData(uid)
    S->>S: 阻止该 UID 再申请
    S->>R: 移除引用、反向关系与计时器
    S->>W: 移除该 UID 的普通请求与重试
    S->>D: 注销对象并丢弃所有该 UID 缓存
    S->>F: 删除 UID 目录
    alt 已删除或不存在
        S->>S: 解除限制
        S-->>A: 成功
    else 删除失败
        S-->>A: Failed，保留限制等待重试
    end
```

Linux 的 lstat 返回 ENOENT 时按已删除处理。拒绝符号链接和非目录目标。删除操作不能调用会重新落盘的普通用户回收路径。保留共享全局文件，空资源在全局提交失败时等待重试。清理失败限制仅在当前进程有效，管理员必须解决底层目录问题并重试，服务重启前确认目录实际状态。

### 停机工作流

```mermaid
sequenceDiagram
    participant P as systemd 或管理员
    participant L as Qt 事件循环
    participant S as Server
    participant R as Resource
    participant D as DTK
    P->>L: SIGTERM 或 SIGINT 经 signalfd 可读
    L->>L: QSocketNotifier 读取并请求 quit
    L->>S: aboutToQuit
    S->>S: 停止监视并撤销计时、引用
    loop 仍持有的资源
        S->>R: 销毁并最后保存
        R->>D: 逐项提交
        D-->>R: 返回结果
        opt 保存失败
            R->>R: 记录失败项
        end
    end
    S->>S: 清空调度表
```

进程在 Qt 建立工作线程前屏蔽这两个信号。异步信号上下文无需调用 Qt。Server 析构再次调用 exit 时资源表已空。最后一次保存失败时进程仍会退出，管理员应在计划停机前调用 sync 并排除写入故障。SIGKILL 无法触发这个流程。

## 6. 接口、验收与故障处理

| 操作 | 成功 | 失败与兼容 |
|---|---|---|
| acquireManager / V2 | o | 账户、清理状态、路径或加载错误时返回错误，不增加引用 |
| value / setValue / reset | v 或空回复 | 拒绝访问为 AccessDenied。重复写保持原有无变化语义 |
| sync(s) | 空回复 | 非法路径或部分保存失败为 Failed，未加载资源空操作 |
| update(s) / reload() | 保留已有接口 | 单项失败保留原快照，批量处理其他项并记录失败 |
| removeUserData(u) | 无数据时可重复执行 | 无权调用由部署策略拦截，清理目录失败为 Failed |

| 用例 | 对应目标 | 输入和判定 |
|---|---|---|
| T01 | G1 | 临时目录被普通文件占用，保存失败。恢复后无新写入也能再次保存，重新加载值正确 |
| T02 | G2 | 写全局和普通键，追加换行后 reload、sync、重启，两个值均保留 |
| T03 | G3 | 两个目标 UID、通用回退、待写和延迟释放同时存在，清理后旧引用和用户任务为零，重新申请只计 1 次 |
| T04 | G4 | 两个不同身份编码为同一路径，第二次注册失败且第一个仍可使用。缩短延迟及重新申请不会误删 |
| T05 | G5 | 父级文件更新后叶子可见。模拟一次加载失败且下轮签名不变，验证仍然重试 |
| T06 | G6 | FileBackend 缺少通用配置返回 fallback，只读写不入缓存，浮点值经 JSON 往返保留声明类型 |
| T07 | G1、G3 | 持续故障 sync 返回错误，恢复后同步成功。删除失败阻止旧数据重载并允许管理员重试 |

常规测试在两个项目各自的测试目标中运行。DTK 的固定临时目录用例串行运行。联合验证以非 root 测试进程和一次性私有总线执行，使用独立 DSG_DATA_DIRS、HOME、STATE_DIRECTORY 和 DBUS_SYSTEM_BUS_ADDRESS。发行版发布前额外验证 systemd 停机、总线策略、真实多用户会话及不同文件系统的替换行为。

## 7. 验证记录与复跑方式

### 7.1 跨仓库条件

配套 DTK 变更见 [linuxdeepin/dtkcore#613](https://github.com/linuxdeepin/dtkcore/pull/613)。在带完整 DTK 开发依赖的构建环境中，先安装该修复，再构建服务及测试。复跑前用 `ldd` 核对服务实际加载的 DTK 库。旧库在失败时可能提前清除待写标记，服务层的重试依赖这个修复。

从 dde-app-services 仓库根目录运行以下命令。私有总线脚本依赖 Python 3、dbus-daemon 和 gdbus。请使用普通测试账户。脚本创建自己的总线、临时元数据与状态目录，进程退出后自动清理。

```bash
cmake -S . -B build -DDTK_VERSION=6 -DBUILD_DOCS=OFF -DBUILD_TESTING=ON -DENABLE_COVERAGE=OFF
cmake --build build --target dde-dconfig-daemon dconfigtest
daemon=build/dconfig-center/dde-dconfig-daemon/dde-dconfig-daemon
ldd "$daemon" | grep -i dtk
dbus-run-session -- sh -ec 'export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
  build/dconfig-center/tests/dconfigtest'
python3 dconfig-center/tests/dconfig_private_bus.py "$daemon"
```

[私有总线测试](../dconfig-center/tests/dconfig_private_bus.py)用三次独立启动检验 T01、T02、T03 和 T07 的外部行为。首次运行写用户及共享键，修改元数据使其重载，用临时文件阻塞缓存目录并验证 sync 返回 Failed。移除障碍后无新修改直接重试。第二次启动核对保存值，删除带未保存修改的用户，重新申请，再写共享键并发送 SIGTERM。第三次启动核对用户默认值和停机前最后一次共享修改。

| 目标 | 代码级验证入口 |
|---|---|
| T01、T02 | DTK 的 `failedSaveRetainsPendingChanges`、`copyPreservesPendingGlobalWriteAndNumericType`，服务的 `failedReleaseRetainsChangesUntilTimedRetry` |
| T03 | `discardIncludesUnownedFallbackAndKeepsOtherUser`、`discardUserCancelsTimersAndReverseReferences`、`discardUserKeepsOtherUsersAndGlobalRetries`、`genericNotificationDoesNotScheduleForwardedWrites` |
| T04 | `validateIdentityAndNormalizeRoot`、`collidingPathKeepsFirstManager`、`rescheduleAndCancelIdleRelease` |
| T05 | `retryParentReloadWithUnchangedSignature`、`reloadWithFileChange` |
| T06 | DTK 的 `valueWithFallback`、`readOnlyDoesNotPopulateUserCache`、`invalidOverrideDoesNotHideLaterValidOverride` 及数值往返测试 |
| T07 | `failedDeletionBlocksOnlyUntilSuccessfulRetry`、私有总线脚本 |

### 7.2 实测范围

本次使用 Qt 6.8.2、GTest 和生成的 QtDBus 代理、适配器独立编译相关源码。服务入口的独立构建省去 DLog 初始化，保留信号、总线、退出与缓存路径。上面的完整 CMake 构建命令供目标环境复跑。当前环境未验证完整发行包、日志组件、systemd 单元及正式系统总线策略。

- 服务端 224 项中 219 项通过，5 项既有日志规则测试跳过。测试集、私有总线脚本及 DTK 客户端联合验证连续执行三轮。每轮删除后旧引用和对应队列项均为 0，再次申请为 1 个引用。
- DTK 相关测试 97/98 通过，dconfig2cpp 4/4 通过。基线同样失败的 `ut_DConfigFile.testLoad` 涉及语言环境。本环境中 AnyLanguage 与 English 比较相等，英文描述取到了默认文本。该断言保持原样。
- 服务与客户端的额外联测覆盖了服务缺席、文件后端、回退和重置、普通保存、重载、持续写故障、故障恢复、用户清理和 DTK 存储。持续故障下客户端能读到新内存值，sync 报错，重启读到旧值。恢复后成功同步再重启，两类键均为新值。

### 7.3 文件签名微基准

在临时的单层 configs 目录建立小型 JSON 文件，直接调用签名扫描函数。对独立采集的新旧表模拟 0%、1%、100% 的 size 改变，用 reload 中的差异计算代码检查变更数。下表是毫秒数。每轮扫描取 7 次的中位数，比较取 11 次的中位数，再对 3 轮取中位数。比较片段以 -O2 编译，扫描用独立测试构建。结果只用于定位开销。

| 文件数 | 递归扫描 | 无变更比较 | 1% 变更比较 | 全变更比较 |
|---:|---:|---:|---:|---:|
| 1,000 | 13.54 | 0.23 | 0.28 | 1.85 |
| 5,000 | 82.43 | 3.26 | 2.35 | 10.16 |
| 10,000 | 115.45 | 6.58 | 5.86 | 19.23 |

本次 5k 到 10k 的三种比较用时比值分别约为 2.02、2.49、1.89。扫描仍占主要耗时，主循环在大目录上可能出现可感知的停顿。此测量不包含元数据重新解析、文件删除、总线往返和桌面负载，不能据此推算整机加速比。正式推广前还需在同一发行版镜像对比新旧版热申请 p95、峰值内存和主循环最大停顿。
