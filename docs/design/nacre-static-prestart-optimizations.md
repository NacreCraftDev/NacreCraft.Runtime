# NacreCraft 静态预配置优化：设计、改动位置与效果规划

## 背景

NacreCraft 客户端通常运行时间短、频繁开关，而服务端长期运行。CoreCLR 默认依赖运行动态信息
（调用计数、动态 PGO、GC 动态适应、线程池 hill-climbing）在程序热起来后再做优化决策，客户端
往往在一次生命周期内等不到这些决策完成。

静态预配置的核心思路：**在启动早期或编译前，用可选的 JSON 配置向 CLR 提供离线已知的
类型/方法热度和优化策略**，把 CLR 原本“运行时观察后再决定”的行为，提前变成“启动时确定的
决定”。所有配置都是可选的；文件不存在时行为与 stock 一致。

本仓库已经实现了一个由启动期 JSON 驱动的静态提示系统；本文档记录已经实现的机制、改动位置、
生效方式，以及后续规划的改动点。

## 优化分类

| 层面 | 机制 | CLR 作用点 | 当前状态 |
|---|---|---|---|
| Tier 升级时机 | `nacre-tiering.json`：按类型调整 call-count 阈值、初始 delay、优先队列、OSR 计数 | `callcounting.cpp`、`codeversion.cpp`、`tieredcompilation.cpp`、`jit/patchpoint.cpp` | 已实现（早期提交） |
| PGO 影响力 | `nacre-pgo.json`：按类型缩放 JIT profile 对内联决策的影响 | `inlinepolicy.cpp`（`ExtendedDefaultPolicy::DetermineMultiplier`） | 已实现（早期提交） |
| JIT 静态优化提示 | `nacre-jit.json`：`tier1`、`inlineBoost`、`blocks`、`devirt` | `method.cpp`、`pgo.cpp`、`inlinepolicy.cpp`、`compiler.cpp`、`importercalls.cpp` | 本次实现 |
| 热点方法预编译 | `nacre-jit.json` 的 `precompile` + `NcRuntime.NotifyLoaderReady()` 后台 `PrepareMethod` | `vm/ncprofileconfig.cpp`、`vm/qcallentrypoints.cpp`、CoreLib `NcRuntime.cs` | 本次实现 |
| GC 角色预设 | `client`/`server` 固定 GC 配置（Server GC、gen0、并发、heap 数等） | `gc/gcconfig.cpp`、`vm/gcenv.ee.cpp` | 规划中 |
| ThreadPool 预设 | 启动时固定最小 worker 数，弱化 hill-climbing 迟滞 | CoreLib `System.Threading.ThreadPool` + VM qcall/配置 | 规划中 |
| 异步链式加载 | 启动时后台扫描依赖并只加载程序集/类型，不执行不 JIT | loader/VM 加载路径（必须与注入器协调） | 规划中 |
| 构建期静态优化 | crossgen2 composite R2R + `dotnet-pgo` 静态 profile | `crossgen2`/`dotnet-pgo`/`ReadyToRunInfo` | 规划中（非 CLR 源码改动） |

## 配置总开关

- `NC_STATIC_OPT`：控制 `nacre-jit.json` 相关静态 JIT 优化，**默认开启**；设置 `NC_STATIC_OPT=0`
  （或 `false`/`off`）可在不重新构建二进制、不修改配置的情况下关闭全部 `nacre-jit.json` 提示。
- `NC_PROFILE_TRACE=1`：输出解析、匹配和 JIT 决策的 `NCPROF:` 追踪信息到 stderr/stdout。
- 配置位置：应用根目录（`AppContext.BaseDirectory` / `APP_CONTEXT_BASE_DIRECTORY`）。
- 加载时机：`EEStartupHelper()` 在 `g_pConfig->sync()` 之后、任何托管代码执行之前调用
  `NCProfileConfig::Initialize()`（`src/coreclr/vm/ncprofileconfig.cpp`）。
- 文件解析失败会向 stderr 打印一次警告并忽略该文件；文件缺失静默。
- 所有配置名按元数据规范类型名匹配：命名空间 `.`、嵌套类型 `+`、泛型定义保留反引号元数
  （例如 ``System.Collections.Generic.List`1``），不带程序集名和泛型实参；方法配置键为
  `完整类型名:方法名`。

## 已实现：启动期权重（早期提交）

### `nacre-tiering.json`

普通 JSON 对象：`{ "完整类型名": 权重 }`（支持注释）。权重范围 `[0.01, 100.0]`，默认 `1.0`。

改动位置：
- `src/coreclr/vm/ncprofileconfig.cpp`：启动解析，生成只读有序表；类型名匹配使用无分配的
  元数据遍历（`IMDInternalImport::GetTypeDefProps/GetNameOfTypeDef/GetNestedClassProps`），
  可在 `GC_NOTRIGGER` 与 `CodeVersionManager` 锁内安全调用。
- `src/coreclr/vm/callcounting.cpp`：`CallCountingManager::SetCodeEntryPoint` 把阈值改为
  `ceil(baseThreshold / weight)`，限制在 `[1, 65535]`。
- `src/coreclr/vm/codeversion.cpp`：存在任意 `weight > 1` 时走“无初始 tiering delay”路径。
- `src/coreclr/vm/tieredcompilation.h/.cpp`：新增高优先级优化队列 `m_priorityMethodsToOptimize`；
  `AsyncPromoteToTier1` 对 `weight > 1` 入优先队列；`GetNextMethodToOptimize` 先取优先队列。
- `src/coreclr/jit/patchpoint.cpp`：`PatchpointTransformer::TransformEntry` 将 OSR 初始 counter
  按 `1/weight` 缩放。

效果：加权类型的方法更快经历 Tier0 → Instrumented → Tier1(+PGO)，启动后极早获得优化代码；
循环方法更早触发 OSR。

### `nacre-pgo.json`

普通 JSON 对象：`{ "完整类型名": 权重 }`（支持注释）。权重范围 `[0.05, 16.0]`，默认 `1.0`。

改动位置：
- `src/coreclr/vm/jithost.cpp`：`JitHost` 通过 `ICorJitHost` 的配置键向 JIT 提供：
  `NcPgoWeightsEnabled`、`NcTierWeightsEnabled`、`NcPgoWeight:<Type>`、`NcTierWeight:<Type>`。
- `src/coreclr/jit/jitconfigvalues.h` / `compiler.cpp` / `compiler.h`：`Compiler::compCompile`
  查询并缓存 `compNcPgoWeightMilli`、`compNcTierWeightMilli`。
- `src/coreclr/jit/inlinepolicy.cpp`：`ExtendedDefaultPolicy::DetermineMultiplier` 中把
  `profileScale` 乘以 `ncPgoWeight`：
  - trusted profile：`multiplier *= (1 - profTrust) + min(freq, 1) * profileScale * pgoWeight`
  - untrusted profile：`multiplier *= min(freq, 1) * profileScale * pgoWeight`
  - 仅在方法有 profile weights 时生效。

效果：不改变 profile 收集时机，只改变 JIT 在已有 PGO 数据下对指定类型的优化倾向。

## 本次实现：`nacre-jit.json` 静态 JIT 提示

### 文件格式

```json
{
  "types": {
    "NacreCraft.World.ChunkManager": {
      "tier1": true,
      "inlineBoost": 2.0
    }
  },
  "methods": {
    "NacreCraft.Network.PacketProcessor:Handle":
    {
      "tier1": true,
      "inlineBoost": 8.0,
      "blocks": {
        "0": 1000,
        "12": 100000,
        "37": 1
      },
      "devirt": {
        "24": "NacreCraft.Network.TcpConnection, NacreCraft.Network"
      }
    }
  }
}
```

- `types`：按完整类型名匹配，作用于该类型定义下的所有方法。
- `methods`：按 `完整类型名:方法名` 匹配；方法项中的字段优先于同名类型项；未设置的字段回退到
  `types` 项。方法名重载共享同一个键（仅按元数据方法名匹配，不带签名）。
- `tier1`（bool）：为 `true` 时该方法不参与 tiered compilation，首次 JIT 直接生成优化代码
  （等价于 `[MethodImpl(MethodImplOptions.AggressiveOptimization)]` 的效果，但可通过配置对
  任意方法指定，无需重编译程序集）。
- `inlineBoost`（number，`[0.25, 16.0]`）：内联增益倍率。在默认 `ExtendedDefaultPolicy` 中：
  - 放大 `maxCodeSize` 上限（乘以倍率，结果限制在 `[8, 4096]`）；
  - 在 `DetermineMultiplier` 结果上乘以倍率。
  用于让指定热点类型/方法更容易内联较大的热路径被调方法。
- `blocks`（object：`IL偏移字符串 -> 正权重`）：静态 basic block 权重提示；由 VM 在
  `PgoManager::getPgoInstrumentationResults` 中合成为 `BasicBlockIntCount` PGO schema 返回给 JIT。
  仅在动态 PGO 和 R2R 静态 profile 都没有数据时作为 fallback；JIT 会经现有
  `fgIncorporateBlockCounts` / `ProfileSynthesis::Run(RepairLikelihoods)` 把这些权重用于 block
  布局、内联频率和循环优化。权重为 32 位无符号整数，单方法最多 512 条。
- `devirt`（object：`IL偏移字符串 -> 程序集限定类型名`）：静态 guarded devirtualization 提示；VM
  用 `TypeName::GetTypeFromAsmQualifiedName` 解析类型为 `TypeHandle`，生成 `GetLikelyClass`
  PGO schema 记录，JIT 的 `pickGDV`/`considerGuardedDevirtualization` 会像消费动态 PGO 类型
  直方图一样使用它，生成类型守卫 + 直接调用 + 慢路径回退。单方法最多 32 条；解析失败时跳过该条。
  类型名需要带程序集名，例如 `Namespace.Type, AssemblyName`。

### 生效链路

1. 启动：`NCProfileConfig::Initialize()` 解析 `nacre-jit.json`（受 `NC_STATIC_OPT` 控制），
   构建按名称排序的 `types`/`methods` 只读表。
2. Tier 选择：类型加载时 `MethodDesc::DetermineAndSetIsEligibleForTieredCompilation()`
   （`src/coreclr/vm/method.cpp`）查询 `NCProfileConfig::IsTier1First(this)`；命中则把该方法
   标记为不参与 tiering，`GetInitialOptimizationTier` / `GetJitFlags` 走优化编译路径（不生成
   Tier0 代码，不创建 call-counting stub）。效果与 `AggressiveOptimization` 相同。
3. 内联增益：JIT `Compiler::compCompile` 通过 `JitHost` 键 `NcJitHintsEnabled` 和
   `NcInlineBoost:<Type>:<Method>` 查询并缓存 `compNcInlineBoostMilli` /
   `compNcInlineHintMatched`；`ExtendedDefaultPolicy::NoteInt` 调整 `maxCodeSize`，
   `DetermineMultiplier` 乘倍率。
4. 静态 PGO/GDV：Tier1 编译时 JIT 调用 `ICorJitInfo::getPgoInstrumentationResults`；
   `PgoManager::getPgoInstrumentationResults` 在 text/dynamic/R2R 数据都不可用时调用
   `GetNcStaticPgoHints`，返回 `PgoSource::Text` 的合成 schema/data（内存布局：
   schema 数组 + 对齐后的 block 计数 + 对齐的 `INT_PTR` TypeHandle）。`PgoSource::Text` 会被
   JIT `fgHaveTrustedProfileWeights()` 视为可信 profile。JIT 用现有 PGO 消费路径优化代码。
5. 结果通过正常的 `CompileCodeVersion` / `ActivateCodeVersion` / precode 发布，下一次调用
   即执行新的 native code。

### 改动文件清单

- `src/coreclr/vm/ncprofileconfig.h/.cpp`：新增 `nacre-jit.json` 解析、类型/方法匹配和查询 API；
  新增 `NC_STATIC_OPT` 开关。
- `src/coreclr/vm/method.cpp`：`tier1` 命中时跳过 tiering eligibility。
- `src/coreclr/vm/jithost.cpp`：新增 `NcJitHintsEnabled` 与 `NcInlineBoost:` 查询。
- `src/coreclr/vm/pgo.cpp`：合成静态 block / devirt PGO schema（fallback）。
- `src/coreclr/jit/jitconfigvalues.h`：新增 `NcJitHintsEnabled` 配置项。
- `src/coreclr/jit/compiler.h/.cpp`：规范化名称查询、缓存 inline boost、与 JitHost 交互。
- `src/coreclr/jit/inlinepolicy.cpp`：应用 `inlineBoost`，并增加 NC trace 输出。
- `src/coreclr/jit/fgprofile.cpp`：在 `NC_PROFILE_TRACE` 下打印静态 profile 的 block 权重。
- `src/coreclr/jit/importercalls.cpp`：在 `NC_PROFILE_TRACE` 下打印 GDV 命中信息。

### 诊断标记（`NC_PROFILE_TRACE=1`）

- `NCPROF: loaded ... jitTypes=N jitMethods=M staticOpt=1`
- `NCPROF: tier1-first method=<Type:Method>`
- `NCPROF: jit inline candidate calleeIL=... maxIL=... boostMilli=... decision=...`
- `NCPROF: jit inline profitability ... multiplier=... threshold=... accepted=...`
- `NCPROF: static pgo hints method=<Type:Method> blocks=N devirt=M`
- `NCPROF: jit block weight ilOffset=... weight=...`
- `NCPROF: jit gdv ilOffset=... classes=... methods=...`
- `NCPROF: jit pgo policy frequency=... weightMilli=... profileScale=... multiplier=...`

测试程序：`E:\nc-opt-test`（独立临时程序，不提交进仓库），分别以
`NC_STATIC_OPT=1`/`NC_STATIC_OPT=0` 运行，对比 trace 和运行时间。

## 验证结果（临时测试程序 `E:\nc-opt-test`）

测试程序包含：
- `NcOptTest.OptTarget.Root(int, bool, IWorker)`：带热/冷分支、一个 315 字节 IL 的被调方法
  `LargeCallee.Compute`、一个接口调用 `worker.Work(x)`；`Main` 中循环 2,000,000 次。
- `NcOptTest.OptTarget.InlineOnlyRoot(int)`：只调用 `LargeCallee.Compute`，用于单独验证
  `inlineBoost` 对超大 IL 被调方法的候选门槛影响。

使用的 `nacre-jit.json`：
```json
{
  "methods": {
    "NcOptTest.OptTarget:Root": {
      "tier1": true,
      "inlineBoost": 16.0,
      "blocks": { "0": 1000, "3": 1000, "21": 1, "26": 1000 },
      "devirt": { "12": "NcOptTest.WorkerA, NcOptTest" }
    },
    "NcOptTest.OptTarget:InlineOnlyRoot": { "tier1": true, "inlineBoost": 16.0 }
  }
}
```

其中 `12` 是 `Root` 中接口 `callvirt` 的 IL 偏移，`0/3/21/26` 是入口、热分支、冷分支和
汇合块的 IL 偏移；`315` 是 `LargeCallee.Compute` 的 IL 大小（默认无 profile 时内联上限为 128）。

验证结果（Windows x64 与 WSL Linux x64 均通过，`DOTNET_TieredPGO=0` 以排除动态 PGO 干扰）：

- 构建：Windows `build.cmd -subset clr -configuration Release` 0 警告 0 错误；Linux WSL
  Ninja `runtime` 目标构建成功。
- 默认开启（`NC_STATIC_OPT` 未设置）+ `NC_PROFILE_TRACE=1`：
  - VM trace：`tier1-first method=NcOptTest.OptTarget:Root`、`tier1-first method=NcOptTest.OptTarget:InlineOnlyRoot`；
  - JIT 通过 JitHost 命中 `NcInlineBoost:...` `milli=16000`；`static pgo hints method=... blocks=4 devirt=1`；
  - JIT 输出 block 权重：`ilOffset=0 weight=1000`、`3 weight=1000`、`21 weight=1`、`26 weight=1000`；
  - JIT 输出 `jit gdv ilOffset=12 classes=1 methods=0`（静态 `devirt` 提示让接口调用进入 GDV）；
  - `InlineOnlyRoot`：`inline candidate calleeIL=315 maxIL=2048 boostMilli=16000 decision=1`，随后
    `inline profitability ... accepted=1`（`multiplier=996.8`）；
  - `Root`：`inline candidate calleeIL=315 maxIL=4096 boostMilli=16000 decision=1`，
    `pgo policy frequency=0.5 ...`，`inline profitability ... accepted=1`（`multiplier=2419.2`）。
- `NC_STATIC_OPT=0`：trace 显示 `static JIT optimizations disabled (NC_STATIC_OPT=0)`，加载统计
  `jitTypes=0 jitMethods=0 staticOpt=0`；无 `tier1-first`、无静态 profile/block 权重、无
  `gdv ilOffset=12`、无 inline boost 候选输出。
- `inlineBoost` 单独对比（`InlineOnlyRoot`，同为 `tier1=true`）：
  - `inlineBoost=1.0`：`inline candidate calleeIL=315 maxIL=128 boostMilli=1000 decision=4`
    （因超过 128 字节 IL 上限被拒绝，未进入 profitability 评估）；整段 2M 循环耗时约 38 ms
    （同配置同次测量；单次运行存在噪声）。
  - `inlineBoost=16.0`：`calleeIL=315 maxIL=2048 boostMilli=16000 decision=1`，
    `accepted=1`。
- 同一测试程序 2,000,000 次 `Root` 循环的 Stopwatch 结果（仅证明趋势，非生产基准）：
  - Windows：默认开启约 22~24 ms，`NC_STATIC_OPT=0` 约 39~41 ms（约 1.7x）。
  - Linux（IL CoreLib）：默认开启约 26 ms，`NC_STATIC_OPT=0` 约 66 ms（约 2.5x）。
- 回归：已有栈溢出测试（重复溢出、GC、catch 返回值、反射 TIE）在 Windows 与 Linux 上均再次通过。

## 注入完成后的热点方法预编译（本次实现）

配置与 API：
- `nacre-jit.json` 的 `methods` 条目增加 `"precompile": true`（可与其他提示字段共存）。
- 触发 API：`System.Runtime.CompilerServices.NcRuntime.NotifyLoaderReady()`（已在
  `System.Runtime/ref/System.Runtime.cs` 增加公开 API 声明；正在执行时重复调用会被忽略）；可选
  `NcRuntime.WaitForPrecompile(int millisecondsTimeout)` 用于等待后台完成。
- 仅当 `NC_STATIC_OPT` 开启且配置有效时生效；关闭时预编译键数量为 0，调用为空操作。

执行流程：
- `NcRuntime.NotifyLoaderReady()` 通过 QCall
  `NcRuntimeConfig_GetPrecompileMethodCount` / `NcRuntimeConfig_GetPrecompileMethodKey` 从 VM 取出
  `Type:Method` 列表；
- 后台线程（`Thread`，`IsBackground = true`）扫描当前 `AppDomain` 已加载程序集，使用
  `Assembly.GetType(typeName, false, false)` 解析类型，`Type.GetMethods` 按元数据方法名匹配，
  对每个非泛型定义方法调用 `RuntimeHelpers.PrepareMethod(method.MethodHandle)`；
- 解析/编译失败逐条吞掉；不执行方法体、不调用构造函数、不触发静态构造函数；`prepared` 只在
  `PrepareMethod` 成功返回后累加；
- 结束时通过 QCall `NcRuntimeConfig_TracePrecompile` 在 `NC_PROFILE_TRACE=1` 下输出
  `NCPROF: managed precompile complete prepared=N/M`。
- 必须在 loader 注入钩子/代码改写完成后调用；提前调用会让目标方法在原位 JIT 并错过注入窗口。

改动位置：
- `src/coreclr/vm/ncprofileconfig.cpp/.h`：解析 `precompile`，维护预编译键列表；
- `src/coreclr/vm/ncruntimeconfig_qcall.h` + `ncprofileconfig.cpp` + `qcallentrypoints.cpp`：
  新增 3 个 QCall；
- `src/coreclr/System.Private.CoreLib/src/System/Runtime/CompilerServices/NcRuntime.cs`：后台解析与
  `PrepareMethod` 流程；
- `src/coreclr/System.Private.CoreLib/System.Private.CoreLib.csproj`：加入新源文件；
- `src/libraries/System.Runtime/ref/System.Runtime.cs`：公开 API 参考声明（也避免 CoreLib 预剪裁
  移除该类型）。

验证（`E:\nc-opt-test`，`PrecompileTarget.Heavy` 约 350 字节 IL，显式静态构造函数写入
`PrecompileProbe.CctorRan`）：
- 默认开启：trace `loaded ... jitMethods=3 precompile=1 ... staticOpt=1`；后台 trace
  `managed precompile complete prepared=1/1`；`precompile-wait=True`；
  `precompile-cctor-before=0`；随后调用 `PrecompileTarget.Heavy` 后 `cctor-after=1`；首次调用
  耗时约 0.11~0.13 ms。
- `NC_STATIC_OPT=0`：无 `managed precompile` trace、`precompile=0`；
  `precompile-cctor-before=0`；首次调用（未预编译）耗时约 0.15~0.20 ms（该微基准方法较小，
  耗时差异有限，主要证据为 `prepared=1/1` trace、`precompile-wait=True` 与 cctor 未提前触发）。

## 规划中（尚未实现）

### 1. GC 角色预设

- 改动点：`src/coreclr/gc/gcconfig.cpp` `GCConfig::Initialize()` 通过
  `GCToEEInterface::GetBooleanConfigValue/GetIntConfigValue` 获取配置；可在
  `src/coreclr/vm/gcenv.ee.cpp` 的两个函数里查询 `NCProfileConfig` 的角色预设（在 GC heap
  创建前生效）。
- 计划新增配置（例如 `nacre-runtime.json` 或 `nacre-jit.json` 的 `gc` 节点）：
  `server`、`concurrent`、`gen0Size`、`lohThreshold`、`heapHardLimit`、`heapCount`、
  `retainVM`、`dynamicAdaptationMode` 等。
- 效果：客户端固定低暂停预算、服务端固定 Server GC/DATAS/亲和性配置，减少运行中 GC 适应过程；
  参数必须在 GC 初始化前读取。

### 2. ThreadPool 静态预设

- 改动点：CoreLib `System.Private.CoreLib` 的 `System.Threading.ThreadPool` 读取启动预设并设置
  最小 worker 数/hill-climbing 参数；VM 通过 qcall 或启动配置暴露 JSON 中的值。需要同时
  重新构建并替换 `System.Private.CoreLib.dll`。
- 效果：避免登录/区块加载突发时线程注入按时间逐个进行导致的延迟，代价是常驻线程和内存增加。

### 3. 异步链式加载（loader 预加载）

- 改动点：在 loader/assembly load 层或启动钩子中，按 `nacre-jit.json` 配置的类型/程序集种子，
  后台调用同 ALC 的 `Assembly.Load` 与类型加载路径，提前完成程序集映射与 TypeHandle 建立。
- 严格边界：**只加载不执行、不触发 cctor、不调用方法、不触发 JIT/PrepareMethod**；禁止
  `Activator`/反射调用/`RunClassConstructor` 等。
- 风险：loader 锁竞争、与 NC 注入器加载顺序/ALC/钩子冲突；无配置时依赖图扫描可能过度加载。
  必须先与注入器确认可安全预载的 API 和时机。
- 效果：降低首次触碰类型时的同步加载 I/O 与 loader 锁等待；冷启动收益大于热重启。

### 4. 构建期 R2R + 静态 PGO

- 改动点：构建管线使用本仓库构建的 `crossgen2` 与 `dotnet-pgo` 生成 `.mibc` profile，对 NC
  程序集做 composite ReadyToRun；运行时通过 `ReadyToRunInfo` 加载 R2R 代码，`PgoManager` 可从
  R2R 镜像读取嵌入 PGO。
- 约束：需要与定制 CLR 同版本 JIT/crossgen2；需要排除依赖 loader 运行时代码改写的方法，或确保
  loader 能处理 R2R 代码。
- 效果：从构建期即获得静态 profile 驱动的布局/内联/类型优化，无需运行时 JIT/预热；是长期
  收益最大的静态优化，但属于构建管线改动而非运行时 JSON。

## 限制与注意事项

- 静态提示是“猜测”：`blocks`/`devirt` 猜错只影响性能（GDV 有类型守卫回退，布局/内联错误可能
  降低局部性能），不影响正确性。
- `tier1` 方法跳过 Tier0，因此不会执行动态 PGO 收集；若需要 PGO 收益，应配合 `blocks`/`devirt`
  静态提示，或只对少量关键方法使用。
- `blocks`/`devirt` 目前仅在动态 PGO 与 R2R 内嵌 profile 都没有数据时生效；动态收集到数据后
  会优先使用动态 profile。
- `inlineBoost` 过大可能引起代码膨胀、I-Cache 压力和 JIT 时间增加；配置范围限制在 0.25~16 倍。
- 方法配置仅按元数据方法名匹配，重载方法共享配置。
- 静态配置在进程启动时读取一次，不热更新；自定义 host 若未提供 `APP_CONTEXT_BASE_DIRECTORY`
  则跳过全部 JSON 配置。
- 本功能不改变默认行为：没有配置文件或 `NC_STATIC_OPT=0` 时不施加任何静态 JIT 提示。
