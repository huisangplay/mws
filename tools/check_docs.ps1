# ===========================================================================
# tools/check_docs.ps1 —— 校验 README 里的代码示例是否真的能用
#
# 为什么需要这个？
#
#   README 是这个项目**唯一的门面文档**。用户第一件事就是复制里面的
#   "快速开始" 代码去编译。如果示例里写了一个不存在的 API
#   （比如曾经写过的 `srv.listen()` —— `Server` 根本没有这个方法），
#   用户第一分钟就得到一个编译错误 —— 这是最伤转化率的失败方式。
#
# 两条检查线：
#
#   1. **完整程序**（代码块里有 `int main`）
#      -> 逐个丢给编译器，必须编译通过。
#
#   2. **片段**（没有 `int main` 的示意代码）
#      -> 不编译（片段缺上下文，编译必然失败，没有意义），
#         而是把里面的 `srv.xxx(` / `res.xxx(` 等方法名
#         和框架的**公开 API 名单**比对 —— 引用了不存在的方法就报错。
#
# 为什么要分开：94 个代码块逐个起 g++ 要 4 分钟；
# 分开之后只要 6 秒（片段走静态检查，只有完整程序才编译）。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/check_docs.ps1
#   powershell -ExecutionPolicy Bypass -File tools/check_docs.ps1 -Strict
#   powershell -ExecutionPolicy Bypass -File tools/check_docs.ps1 -DumpApi
#
#   -Strict   片段也编译（缺上下文也会被报出来，慢）
#   -DumpApi  打印提取到的公开 API 名单（调试用）
#   -Readme   指定要检查的 README（默认 README.md）
#
# 退出码：0 = 通过，1 = 有问题，2 = 环境不对（找不到编译器等）
# ===========================================================================
param(
    [switch]$Strict,
    [switch]$DumpApi,
    [string]$Readme = 'README.md'
)

$ErrorActionPreference = 'Stop'

# ⚠️ 必须锚定到**脚本所在的仓库根目录**，不能用当前工作目录 ——
#    ctest 跑测试时的工作目录是 build/，不是仓库根，
#    用相对路径会找不到 include/ 和 vendor/。
$RepoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $RepoRoot

# ---------------------------------------------------------------------------
# 环境探测
# ---------------------------------------------------------------------------
$compiler = $null
foreach ($c in @('g++', 'clang++')) {
    $cmd = Get-Command $c -ErrorAction SilentlyContinue
    if ($cmd) { $compiler = $cmd.Source; break }
}
if (-not $compiler) {
    Write-Error "找不到 C++ 编译器（g++ 或 clang++）"
    exit 2
}

if (-not (Test-Path $Readme)) {
    Write-Error "找不到 $Readme"
    exit 2
}
# 绝对化 —— ctest 传进来的可能是相对路径
if (-not [System.IO.Path]::IsPathRooted($Readme)) {
    $Readme = Join-Path $RepoRoot $Readme
}

# ---------------------------------------------------------------------------
# include 路径
#
# ⚠️ 必须用**源码树**（include/mws/），不能用发布版的单头文件 ——
#
#    发布产物只有 build/release/include/mws.hpp 一个文件，
#    单独的头文件（mws_signal.hpp / mws_config.hpp / mws_time.hpp ...）
#    **不存在**于发布包里。
#
#    而 README 里明确教用户分开 include：
#        #include "mws.hpp"
#        #include "mws_signal.hpp"
#    这是**源码树**的用法，不是发布包的用法（发布包只有一个 mws.hpp）。
#
#    所以这里用源码树 —— 和用户 git clone 之后的体验一致。
# ---------------------------------------------------------------------------
$incs = @()
$incs += '-Iinclude/mws'
$incs += '-Iinclude'
if (Test-Path 'vendor/include') { $incs += '-Ivendor/include' }
foreach ($sub in @('zlib', 'uWebSockets', 'uSockets', 'brotli', 'zstd')) {
    if (Test-Path "vendor/include/$sub") { $incs += "-Ivendor/include/$sub" }
}

# 用**唯一**的临时目录 —— 并发跑两个实例时不会互相删掉对方的目录
$tmpRoot = Join-Path $RepoRoot 'build'
if (-not (Test-Path $tmpRoot)) { New-Item -ItemType Directory -Force -Path $tmpRoot | Out-Null }
$tmp = Join-Path $tmpRoot ("_doccheck_" + [System.Diagnostics.Process]::GetCurrentProcess().Id)
if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue }
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

# ---------------------------------------------------------------------------
# 静态 API 名录
#
# 为什么需要这个？
#
#   编译检查只能验证「完整程序」。而 README 里绝大多数代码块是**片段**
#   （没有 int main），片段里 `srv.get(...)` 因为 `srv` 没声明，
#   编译会在第一行就停 —— 根本走不到 `srv.listen(...)` 那一行，
#   于是**写错的方法名根本发现不了**。
#
#   解决办法：把框架头文件里的公开方法名抓出来，做**名字比对**。
#   片段里出现的 `srv.xxx(` / `res.xxx(` / `req.xxx(` 全部拿去比对，
#   找不到对应的公开方法就报错。
#
# 这比编译快得多（不用起编译器），而且能覆盖片段。
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# 静态 API 名录 —— 按**类**抓公开成员函数
#
# ⚠️ 不能简单地「把所有出现过的函数名收进来」——
#    那样 `app_->listen(...)`（listen_one 的内部实现）会让 `listen`
#    看起来「存在」，正好漏掉 `Server::listen()` 根本不存在这个 bug。
#
# 正确做法：定位 `class Server {` / `class Res {` / `class Req {` 这些类的
# 花括号范围，只取 **public 区段**里的成员函数名。
# ---------------------------------------------------------------------------
function Get-PublicMethods {
    param([string]$HeaderPath, [string]$ClassName)

    $lines = Get-Content $HeaderPath
    $methods = @()

    # ⚠️ 可能匹配到**多个**同名类 —— 比如 `detail::JsonParser`（私有成员）
    #    和公开的别名 `json::JsonParser`。
    #    这里扫**所有**匹配的类，把 public 方法合并起来。
    #    （漏掉私有类没关系 —— 合并只会让名单更全，不会更严。）
    for ($start = 0; $start -lt $lines.Count; $start++) {
        $ln0 = $lines[$start]
        # 跳过前置声明（`class Res;`）
        if ($ln0 -notmatch "^\s*(class|struct)\s+$ClassName\b") { continue }
        if ($ln0 -notmatch '\{') { continue }

        $depth = 0
        foreach ($ch in $ln0.ToCharArray()) {
            if ($ch -eq '{') { $depth++ }
            elseif ($ch -eq '}') { $depth-- }
        }
        $access = 'private'

        for ($i = $start; $i -lt $lines.Count; $i++) {
            $ln = $lines[$i]

            # ---- 成员函数 ----
            #
            # 只在**类体顶层**取成员 —— 嵌套类/lambda 里的不算。
            #
            # ⚠️ 深度要用**本行处理前**的值：
            #    `Server& max_body_size(size_t bytes) {` 这一行既声明了方法
            #    又打开了函数体 —— 如果先更新深度，这行的深度就成了 2，
            #    方法会被当成「嵌套在函数体里」而漏掉。
            #
            # ⚠️ 两种写法都要覆盖：
            #   1. `Res& fail(...)`        —— 返回类型和名字在同一行
            #   2. `const std::vector<X>&` 换行后 `multipart_parts() const {`
            #      —— 返回类型在**上一行**，名字自己起头
            if ($depth -eq 1) {
                if ($ln -match '^\s*(public|protected|private)\s*:') {
                    $access = $matches[1]
                } elseif ($access -eq 'public') {
                    if ($ln -match '^\s*(?:\[\[nodiscard\]\]\s*)?(?:static\s+|virtual\s+|inline\s+|constexpr\s+|explicit\s+|friend\s+)*[A-Za-z_][\w:<>,\s\*&]*?\s([a-z_]\w*)\s*\(') {
                        $methods += $matches[1]
                    }
                    elseif ($ln -match '^\s*([a-z_]\w*)\s*\([^)]*\)\s*(?:const\s*)?(?:noexcept\s*)?(?:->[^\{]+)?\{?\s*$') {
                        $methods += $matches[1]
                    }
                }
            }

            # ---- 深度更新（放在方法检查**之后**）----
            if ($i -gt $start) {
                $lineDepth = $depth
                foreach ($ch in $ln.ToCharArray()) {
                    if ($ch -eq '{') { $lineDepth++ }
                    elseif ($ch -eq '}') { $lineDepth-- }
                }
                $depth = $lineDepth
            }

            # 类体结束
            if ($depth -le 0) { break }
        }
    }
    return $methods
}

$knownNames = New-Object 'System.Collections.Generic.HashSet[string]'

# ---- 框架各类的公开方法 ----
$classMap = @{
    'mws.hpp'            = @('Server', 'Req', 'Res', 'RouteGroup', 'RouteBuilder', 'Ctx',
                             'ThreadPool')
    'mws_result.hpp'     = @('ApiError', 'Result')
    'mws_router.hpp'     = @('RouteSupport', 'RouteMeta', 'ParamConstraint')
    'mws_client.hpp'     = @('Client', 'ClientResponse', 'ConnectionPool')
    'mws_validate.hpp'   = @('Validator', 'ValidationError')
    'mws_config.hpp'     = @('Config', 'Source')
    'mws_json.hpp'       = @('JsonValue', 'JsonParser')
    'mws_multipart.hpp'  = @('MultipartParser', 'MultipartPart')
    'mws_ws.hpp'         = @('WsServer', 'SimpleWs', 'Conn', 'Behavior')
    'mws_ws_client.hpp'  = @('WsClient', 'WsMessage')
    'mws_signal.hpp'     = @('ShutdownGuard')
    'mws_stream.hpp'     = @('StaticFiles')
    'mws_http.hpp'       = @('ByteRange')
    'mws_middleware.hpp' = @('HealthState', 'AccessLogRecord')
}
foreach ($file in $classMap.Keys) {
    $path = Join-Path 'include/mws' $file
    if (-not (Test-Path $path)) { continue }
    foreach ($cn in $classMap[$file]) {
        $ms = Get-PublicMethods -HeaderPath $path -ClassName $cn
        if ($DumpApi) {
            Write-Host ("  {0,-18} {1} 个: {2}" -f $cn, $ms.Count, (($ms | Sort-Object -Unique) -join ' '))
        }
        foreach ($mn in $ms) {
            [void]$knownNames.Add($mn)
        }
    }
}

# ---- 命名空间里的自由函数（Err:: / mw:: / time:: ... ...）----
foreach ($h in @('include/mws/mws_result.hpp', 'include/mws/mws_middleware.hpp',
                 'include/mws/mws_time.hpp', 'include/mws/mws_http.hpp',
                 'include/mws/mws_url.hpp', 'include/mws/mws_str.hpp',
                 'include/mws/mws_compress.hpp', 'include/mws/mws_decompress.hpp',
                 'include/mws/mws_sse.hpp', 'include/mws/mws_signal.hpp',
                 'include/mws/mws_stream.hpp', 'include/mws/mws_multipart.hpp',
                 # logger.hpp 在 include/ 根下（和 mws/ 平级），不是 mws 的一部分
                 'include/logger.hpp')) {
    if (-not (Test-Path $h)) { continue }
    $txt = Get-Content $h -Raw
    # namespace 作用域里的函数定义：`inline ret name(` / `ret name(`
    foreach ($mm in [regex]::Matches($txt, '(?m)^\s{0,4}(?:inline\s+|constexpr\s+|template\s*<[^>]*>\s*)*[A-Za-z_][\w:<>,\s\*&]*?\s([a-z_]\w*)\s*\(')) {
        [void]$knownNames.Add($mm.Groups[1].Value)
    }
}

# ---- logger.hpp 的 lg:: 自由函数 + 类方法 ----
if (Test-Path 'include/logger.hpp') {
    $lgPath = Join-Path $RepoRoot 'include/logger.hpp'
    foreach ($cn in @('logger', 'cfg', 'config')) {
        foreach ($mn in (Get-PublicMethods -HeaderPath $lgPath -ClassName $cn)) {
            [void]$knownNames.Add($mn)
        }
    }
    # lg 命名空间里的自由函数（init / create / set_level / flush ...）
    $lgTxt = Get-Content $lgPath -Raw
    foreach ($mm in [regex]::Matches($lgTxt, '(?m)^inline\s+[A-Za-z_][\w:<>,\s\*&]*?\s([a-z_]\w*)\s*\(')) {
        [void]$knownNames.Add($mm.Groups[1].Value)
    }
    # LOG_* / LOG_TO / LOG_RAW_* 宏
    foreach ($mm in [regex]::Matches($lgTxt, '#define\s+(LOG_\w+)')) {
        [void]$knownNames.Add($mm.Groups[1].Value)
    }
}

# ---- 类型名 ----
$apiSrc = ''
Get-ChildItem 'include/mws/*.hpp' | ForEach-Object { $apiSrc += (Get-Content $_.FullName -Raw) }
if (Test-Path 'include/logger.hpp') { $apiSrc += (Get-Content 'include/logger.hpp' -Raw) }
foreach ($mm in [regex]::Matches($apiSrc, '(?<![\w])(class|struct|enum|namespace|using)\s+([A-Za-z_]\w+)')) {
    [void]$knownNames.Add($mm.Groups[2].Value)
}

# 常见标准库 / 第三方名字（不在框架头文件里，但示例里合法使用）
foreach ($n in @('main', 'printf', 'puts', 'cout', 'endl', 'cin', 'string', 'string_view',
                 'vector', 'map', 'unordered_map', 'optional', 'shared_ptr', 'unique_ptr',
                 'chrono', 'thread', 'mutex', 'atomic', 'function', 'move', 'forward',
                 'to_string', 'stoi', 'getline', 'fopen', 'fclose', 'fread', 'fwrite',
                 'ifstream', 'ofstream', 'filesystem', 'filesystem_path', 'make_shared',
                 'make_unique', 'bind', 'async', 'await', 'this_thread', 'sleep_for',
                 'lock_guard', 'unique_lock', 'condition_variable', 'array', 'span',
                 'init_list', 'tuple', 'pair', 'any', 'variant', 'optional',
                 'sort', 'find', 'begin', 'end', 'size', 'empty', 'data', 'c_str',
                 'str', 'substr', 'append', 'push_back', 'emplace', 'clear', 'count',
                 'value', 'has_value', 'reset', 'swap', 'operator', 'at', 'front', 'back',
                 # 异常对象的方法（catch (const std::exception& e) { e.what(); }）
                 'what', 'code', 'category', 'message',
                 # std::string_view 的方法（C++20）
                 'starts_with', 'ends_with', 'contains', 'substr', 'find', 'rfind',
                 'npos', 'remove_prefix', 'remove_suffix', 'subview',
                 # 标准库容器的常用方法（对象名检查放宽后会碰到这些）
                 'insert', 'erase', 'remove', 'contains', 'find', 'rfind', 'replace',
                 'resize', 'reserve', 'shrink_to_fit', 'assign', 'join', 'split',
                 'get', 'put', 'first', 'second', 'lock', 'unlock', 'wait', 'notify',
                 'joinable', 'detach', 'sleep_for', 'sleep_until', 'now', 'count',
                 'to_string', 'from_chars', 'stoi', 'stod', 'stol', 'stoll',
                 'getline', 'close', 'open', 'is_open', 'read', 'write', 'seek',
                 'tell', 'eof', 'good', 'fail', 'flush', 'put', 'rdbuf',
                 'path', 'filename', 'extension', 'stem', 'parent_path',
                 'exists', 'is_directory', 'is_regular_file', 'file_size',
                 'create_directories', 'remove_all', 'remove', 'rename', 'copy',
                 'current_path', 'temp_directory_path', 'absolute', 'canonical',
                 'lexically_normal', 'has_parent_path', 'replace_extension',
                 'year', 'month', 'day', 'hour', 'minute', 'second', 'millisecond',
                 'count', 'duration', 'time_since_epoch')) {
    [void]$knownNames.Add($n)
}

# ---------------------------------------------------------------------------
# 提取代码块
# ---------------------------------------------------------------------------
if ($DumpApi) {
    Write-Host ""
    Write-Host "已知名字总数: $($knownNames.Count)" -ForegroundColor Cyan
    foreach ($n in @('listen', 'run', 'routes', 'openapi_json', 'get', 'fail', 'text', 'param')) {
        Write-Host ("  {0,-16} {1}" -f $n, $(if ($knownNames.Contains($n)) { '存在' } else { '*** 不存在 ***' }))
    }
    exit 0
}

$md = Get-Content $Readme -Raw
$fence = [char]96 + [char]96 + [char]96
$pattern = [regex]::Escape($fence) + 'cpp\r?\n(.*?)' + [regex]::Escape($fence)
$blocks = [regex]::Matches($md, $pattern, [System.Text.RegularExpressions.RegexOptions]::Singleline)

Write-Host "README: $Readme" -ForegroundColor Cyan
Write-Host "编译器: $compiler" -ForegroundColor Cyan
Write-Host "cpp 代码块: $($blocks.Count) 个" -ForegroundColor Cyan
Write-Host ""

$fullFail = @()   # 完整程序编译失败
$apiFail  = @()   # 片段里出现不存在的 API
$checked  = 0
$fragStatic = 0

$i = 0
foreach ($m in $blocks) {
    $b = $m.Groups[1].Value
    $i++

    # 纯说明性代码块（没碰 mws API）跳过
    if ($b -notmatch 'mws::|srv\.|res\.|req\.') { continue }

    # ---- 静态 API 名字检查（对片段也有效）----
    #
    # 这是片段唯一能查出「写了不存在的方法」的办法。
    #
    # ⚠️ 不能只查固定的几个对象名（srv/res/req/...）——
    #    之前就漏过 `part.collect_field()`：
    #    对象名 `part` 不在名单里，所以根本没查。
    #
    # 正确做法：**任何** `标识符.方法(` 都查。
    # 误报（用户自己定义的类型的方法）由「名字在框架公开 API 里出现过」
    # 这个条件兜住 —— 自定义方法名几乎不可能和框架重名。
    #
    # ⚠️ 还要**剥掉注释** —— README 里会用注释写伪代码（比如
    #    `//   body = JSON.parse(res.body)` 这种 JS 示例），
    #    那些不是 C++ 代码，不能拿来查 API。
    $bNoComment = ($b -split "`n" | ForEach-Object {
        $t = $_
        # 去掉行尾注释（注意别碰字符串里的 //）
        $t = [regex]::Replace($t, '(?<!:)//.*$', '')
        # 去掉 /* ... */ 单行形式
        $t = [regex]::Replace($t, '/\*.*?\*/', '')
        $t
    }) -join "`n"

    $unknown = @()
    foreach ($cm in [regex]::Matches($bNoComment, '(?<![\w])([A-Za-z_]\w*)\s*\.\s*([A-Za-z_]\w*)\s*\(')) {
        $obj  = $cm.Groups[1].Value
        $name = $cm.Groups[2].Value
        # 跳过标准库 / 常见类型的方法（std::string 的 substr 等）
        if ($obj -in @('std', 'string', 'vector', 'map', 'unordered_map', 'shared_ptr',
                      'unique_ptr', 'optional', 'filesystem', 'chrono', 'thread', 'mutex',
                      'cout', 'cin', 'cerr', 'endl', 'this_thread', 'filesystem_path',
                      # 异常对象：catch (const std::exception& e) { e.what(); }
                      'exception', 'runtime_error', 'logic_error', 'invalid_argument',
                      'out_of_range', 'overflow_error', 'system_error',
                      # 智能指针 / 可选值
                      'weak_ptr', 'variant', 'any', 'reference_wrapper',
                      # C++20 std::stop_token（协作式取消）
                      'tok', 'stop_token', 'stop_source')) {
            continue
        }
        if (-not $knownNames.Contains($name)) {
            $unknown += "$obj.$name"
        }
    }
    if ($unknown.Count -gt 0) {
        $apiFail += [pscustomobject]@{
            Idx = $i
            Err = ("引用了不存在的 API: " + (($unknown | Sort-Object -Unique) -join ', '))
            Body = $b
        }
        continue
    }

    $hasMain = $b -match 'int\s+main\s*\('
    $isFull  = $hasMain -and ($b -match 'mws::')

    # ---- 只编译「完整程序」----
    #
    # ⚠️ 性能：94 个代码块逐个起 g++ 大约要 4 分钟。
    #    但**片段**本来就编译不过（缺上下文），编译它们没有意义 ——
    #    片段的 API 正确性已经由上面的静态检查覆盖了。
    #
    #    所以：完整程序 -> 编译；片段 -> 只做静态检查。快 10 倍。
    if (-not $isFull -and -not $Strict) {
        $fragStatic++
        continue
    }
    if (-not $isFull -and $Strict) {
        # -Strict 下片段也要编译（此时「缺上下文」也会被报出来）
        $fragStatic++
    }

    $body = $b
    if ($body -notmatch '#include') {
        $body = "#include `"mws.hpp`"`n#include <string>`n#include <cstdio>`n" + $body
    }
    if (-not $hasMain) {
        $body += "`nint main(){return 0;}`n"
    }

    $src = Join-Path $tmp "blk$i.cpp"
    # 目录可能被并发实例清掉 —— 保险起见确保它还在
    if (-not (Test-Path $tmp)) { New-Item -ItemType Directory -Force -Path $tmp | Out-Null }
    [System.IO.File]::WriteAllText($src, $body, (New-Object System.Text.UTF8Encoding $false))

    # 编译器的 stderr 在 PowerShell 里会被当成 error record，
    # 在 $ErrorActionPreference='Stop' 下会**中断脚本**。
    # 这里临时降级 —— 真正的失败通过 $LASTEXITCODE 判断。
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    # 发布包示例必须检查合并头，不能误用源码版同名头文件。
    $checkIncs = $incs
    $checkStandard = '-std=c++20'
    if ($body -match '// doccheck: release-header') {
        $releaseInclude = Join-Path $RepoRoot 'build/release/include'
        if (-not (Test-Path (Join-Path $releaseInclude 'mws.hpp'))) {
            $ErrorActionPreference = $prevEap
            Write-Error '发布头文件不存在，请先运行 cmake --build build --target release'
            exit 2
        }
        $checkIncs = @("-I$releaseInclude")
        $checkStandard = '-std=c++23'
    }
    $out = & $compiler $checkStandard -fsyntax-only @checkIncs $src 2>&1 | Out-String
    $ErrorActionPreference = $prevEap
    $ok = ($LASTEXITCODE -eq 0)
    $checked++

    if ($ok) { continue }

    $err = ($out -split "`n" | Where-Object { $_ -match 'error:' } | Select-Object -First 1)
    if (-not $err) {
        $err = ($out -split "`n" | Where-Object { $_.Trim() -ne '' } | Select-Object -First 1)
    }
    $err = $err.Trim()

    # 片段：只在「API 不存在」时报错（缺上下文是正常的）
    #
    # ⚠️ 关键区分：
    #   'srv' does not name a type      → 片段缺上下文（没声明 srv）—— **正常**
    #   'class mws::Server' has no member named 'listen'
    #                                  → 文档引用了不存在的 API —— **要报**
    #
    # 所以只匹配「成员不存在」类的错误，不匹配「类型不存在」类的错误。
    $apiMissing = $err -match "has no member named|is not a member|no member named"

    if ($isFull) {
        $fullFail += [pscustomobject]@{ Idx = $i; Err = $err; Body = $b }
    } elseif ($apiMissing) {
        $apiFail += [pscustomobject]@{ Idx = $i; Err = $err; Body = $b }
    } elseif ($Strict) {
        $apiFail += [pscustomobject]@{ Idx = $i; Err = $err; Body = $b }
    }
}

Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue

# ---------------------------------------------------------------------------
# 报告
# ---------------------------------------------------------------------------
Write-Host "检查了 $checked 个含 mws API 的代码块（编译 $checked 个完整程序，静态检查 $fragStatic 个片段）" -ForegroundColor Cyan
Write-Host ""

if ($fullFail.Count -eq 0 -and $apiFail.Count -eq 0) {
    Write-Host "✓ README 里的示例全部通过" -ForegroundColor Green
    exit 0
}

if ($fullFail.Count -gt 0) {
    Write-Host "✗ 完整程序示例编译失败: $($fullFail.Count) 个" -ForegroundColor Red
    foreach ($f in $fullFail) {
        Write-Host ""
        Write-Host "  --- 代码块 #$($f.Idx): $($f.Err)" -ForegroundColor Red
        ($f.Body -split "`n" | Select-Object -First 12) | ForEach-Object {
            Write-Host "      $($_.TrimEnd())"
        }
    }
    Write-Host ""
}

if ($apiFail.Count -gt 0) {
    Write-Host "✗ 示例里引用了不存在的 API: $($apiFail.Count) 个" -ForegroundColor Red
    foreach ($f in $apiFail) {
        Write-Host ""
        Write-Host "  --- 代码块 #$($f.Idx): $($f.Err)" -ForegroundColor Red
        ($f.Body -split "`n" | Select-Object -First 8) | ForEach-Object {
            Write-Host "      $($_.TrimEnd())"
        }
    }
    Write-Host ""
}

exit 1
