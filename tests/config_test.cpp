// ===========================================================================
// config_test.cpp —— mws_config.hpp 单元测试
//
// 验证点：
//   * 类型安全读取（int / double / bool / str / list）
//   * 全量错误收集（一次报出所有问题）
//   * .env 解析（引号 / 注释 / export / 空值）
//   * INI 解析（段落 / 别名 / 注释）
//   * 声明式校验（Validator）
//   * 优先级合并（env > dotenv > ini）
// ===========================================================================

#include "mws/mws_config.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using namespace mws;
using namespace mws::config;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, desc)                                                       \
    do {                                                                        \
        if (cond) { ++g_pass; }                                                 \
        else {                                                                 \
            ++g_fail;                                                           \
            std::printf("  [FAIL] %s\n", std::string(desc).c_str());                                 \
            std::printf("         at %s:%d\n", __FILE__, __LINE__);              \
        }                                                                       \
    } while (0)

#define CHECK_EQ(a, b, desc)                                                    \
    do {                                                                        \
        auto _a = (a);                                                          \
        auto _b = (b);                                                          \
        if (_a == _b) { ++g_pass; }                                            \
        else {                                                                 \
            ++g_fail;                                                           \
            std::printf("  [FAIL] %s\n", std::string(desc).c_str());                                 \
            std::printf("         at %s:%d\n", __FILE__, __LINE__);              \
        }                                                                       \
    } while (0)

// 字符串专用（带实际值输出）
#define CHECK_STR(a, b, desc)                                                   \
    do {                                                                        \
        auto _a = (a);                                                          \
        auto _b = (b);                                                          \
        if (_a == _b) { ++g_pass; }                                            \
        else {                                                                 \
            ++g_fail;                                                           \
            std::printf("  [FAIL] %s\n", std::string(desc).c_str());                                 \
            std::printf("         got:      %s\n", std::string(_a).c_str());     \
            std::printf("         expected: %s\n", std::string(_b).c_str());     \
            std::printf("         at %s:%d\n", __FILE__, __LINE__);              \
        }                                                                       \
    } while (0)

// ---------------------------------------------------------------------------
static void test_basic_types() {
    std::printf("test_basic_types\n");
    Source src;
    src["PORT"] = "8080";
    src["RATIO"] = "0.75";
    src["DEBUG"] = "true";
    src["NAME"] = "hello";
    src["LIST"] = "a, b ,c";
    src["BAD_INT"] = "notanumber";
    // 超过 32 位 int 范围（毫秒时间戳级别）
    src["BIG_NUM"] = "9007199254740993";   // 2^53 + 1
    src["EMPTY_LIST"] = "";

    Config cfg(src);

    CHECK(cfg.has("PORT"), "has PORT");
    CHECK(!cfg.has("NOPE"), "has NOPE == false");
    CHECK(cfg.size() == 8, "size == 8");

    CHECK_STR(cfg.get_str("NAME"), std::string("hello"), "get_str");
    CHECK_EQ(cfg.get_int("PORT", 1), 8080, "get_int");
    CHECK(cfg.get_double("RATIO", 0.0) == 0.75, "get_double");
    CHECK(cfg.get_bool("DEBUG", false) == true, "get_bool");

    // 缺失 -> fallback
    CHECK_STR(cfg.get_str("MISSING", "def"), std::string("def"), "缺失用 fallback");
    CHECK(cfg.get_int("MISSING", 42) == 42, "缺失 int fallback");

    // try_* 不记错误
    CHECK(!cfg.try_int("MISSING").has_value(), "try_int 缺失返回 nullopt");
    CHECK(!cfg.try_int("BAD_INT").has_value(), "try_int 非法返回 nullopt");

    // 列表
    auto list = cfg.get_list("LIST");
    CHECK(list.size() == 3, "列表 3 项");
    if (list.size() == 3) {
        CHECK_STR(list[0], std::string("a"), "列表 0");
        CHECK_STR(list[1], std::string("b"), "列表 1");
        CHECK_STR(list[2], std::string("c"), "列表 2");
    }
    CHECK(cfg.get_list("MISSING").empty(), "缺失列表为空");

    // ---- 64 位整数 ----
    //
    // ⚠️ 以前只有 try_int64()，没有 get_int64() ——
    //    不对称（其它类型都是 get/try 一对），
    //    而且拿不到「缺失时用 fallback」的能力。
    CHECK(cfg.try_int64("BIG_NUM").value_or(0) == 9007199254740993LL,
          "try_int64 能取到超出 int 范围的值");
    CHECK(cfg.get_int64("BIG_NUM", 0) == 9007199254740993LL,
          "get_int64 能取到超出 int 范围的值");
    CHECK(cfg.get_int64("MISSING", -1) == -1,
          "get_int64 缺失时用 fallback");
    CHECK(!cfg.try_int64("MISSING").has_value(),
          "try_int64 缺失返回 nullopt");
    CHECK(!cfg.try_int64("BAD_INT").has_value(),
          "try_int64 非法返回 nullopt");

    // ---- try_list ----
    //
    // ⚠️ 以前只有 get_list()，没有 try_list() ——
    //    「配置项没写」和「配置项写了但是空的」分不开。
    CHECK(cfg.try_list("MISSING").has_value() == false,
          "try_list 缺失返回 nullopt");
    CHECK(cfg.try_list("LIST").has_value(),
          "try_list 存在时返回列表");
    auto empty_list = cfg.try_list("EMPTY_LIST");
    CHECK(empty_list.has_value() && empty_list->empty(),
          "try_list 能区分「写了但是空的」和「没写」");
}

// ---------------------------------------------------------------------------
static void test_error_collection() {
    std::printf("test_error_collection\n");
    Source src;
    src["BAD_INT"] = "xyz";
    src["BAD_BOOL"] = "maybe";

    Config cfg(src);
    // 故意触发多个错误（结果不用，但会记录错误）
    (void)cfg.get_int("MISSING1");
    (void)cfg.get_int("BAD_INT");
    (void)cfg.get_bool("MISSING2");
    (void)cfg.get_bool("BAD_BOOL");

    CHECK(!cfg.ok(), "有错误时 ok() == false");
    CHECK(cfg.error_count() == 4, "错误数 == 4");

    // 错误信息可读
    std::string txt = cfg.error_text();
    CHECK(txt.find("MISSING1") != std::string::npos, "错误文本含键名");
    CHECK(txt.find("不是合法整数") != std::string::npos, "错误文本含原因");

    // JSON 格式合法
    std::string js = cfg.error_json();
    CHECK(js.front() == '[' && js.back() == ']', "错误 JSON 是数组");
    CHECK(js.find("\"key\"") != std::string::npos, "错误 JSON 含 key 字段");

    // 清空
    cfg.clear_errors();
    CHECK(cfg.ok(), "clear_errors 后 ok()");
}

// ---------------------------------------------------------------------------
static void test_dotenv_parsing() {
    std::printf("test_dotenv_parsing\n");
    std::string text =
        "# 这是注释\n"
        "KEY1=value1\n"
        "KEY2=\"带引号\"\n"
        "KEY3='单引号'\n"
        "export KEY4=exported\n"
        "KEY5=\n"
        "KEY6=value with spaces\n"
        "KEY7=value # 行尾注释\n"
        "KEY8=has#hash\n"
        "KEY9=\"quoted\" # 行尾注释\n"
        "KEY10='single' # 行尾注释\n"
        "\n"
        "   \n"
        "  SPACED  =  trimmed  \n";

    std::vector<ConfigError> errs;
    Source src = parse_dotenv(text, &errs);

    CHECK(errs.empty(), "无解析错误");
    CHECK_STR(src["KEY1"], std::string("value1"), "KEY1");
    CHECK_STR(src["KEY2"], std::string("带引号"), "KEY2 去双引号");
    CHECK_STR(src["KEY3"], std::string("单引号"), "KEY3 去单引号");
    CHECK_STR(src["KEY4"], std::string("exported"), "KEY4 去 export 前缀");
    CHECK_STR(src["KEY5"], std::string(""), "KEY5 空值");
    CHECK_STR(src["KEY6"], std::string("value with spaces"), "KEY6 保留空格");
    CHECK_STR(src["KEY7"], std::string("value"), "KEY7 去行尾注释");
    CHECK_STR(src["KEY8"], std::string("has#hash"), "KEY8 # 不是注释");
    CHECK_STR(src["KEY9"], std::string("quoted"), "KEY9 去引号并去行尾注释");
    CHECK_STR(src["KEY10"], std::string("single"), "KEY10 去单引号并去行尾注释");
    CHECK_STR(src["SPACED"], std::string("trimmed"), "SPACED 去空格");
    CHECK(src.size() == 11, "共 11 项");

    // 非法行
    std::vector<ConfigError> errs2;
    Source src2 = parse_dotenv("GOOD=1\nBADLINE\n=novalue\n", &errs2);
    CHECK(errs2.size() == 2, "2 个错误行");
    CHECK(src2.size() == 1, "只保留 1 个合法项");
    CHECK_STR(src2["GOOD"], std::string("1"), "GOOD 保留");
}

// ---------------------------------------------------------------------------
static void test_ini_parsing() {
    std::printf("test_ini_parsing\n");
    std::string text =
        "; 注释\n"
        "# 也是注释\n"
        "global_key = gv\n"
        "\n"
        "[server]\n"
        "port = 8080\n"
        "host = 0.0.0.0\n"
        "\n"
        "[db]\n"
        "url = postgres://localhost/app\n"
        "pool = 10\n";

    std::vector<ConfigError> errs;
    Source src = parse_ini(text, &errs);

    CHECK(errs.empty(), "无解析错误");
    CHECK_STR(src["global_key"], std::string("gv"), "段落外键");
    CHECK_STR(src["server.port"], std::string("8080"), "server.port");
    CHECK_STR(src["server.host"], std::string("0.0.0.0"), "server.host");
    CHECK_STR(src["db.url"], std::string("postgres://localhost/app"), "db.url");

    // 下划线别名
    CHECK_STR(src["server_port"], std::string("8080"), "server_port 别名");
    CHECK_STR(src["db_pool"], std::string("10"), "db_pool 别名");
}

// ---------------------------------------------------------------------------
static void test_toml_parsing() {
    std::printf("test_toml_parsing\n");
    const std::string text =
        "title = \"mws\"\n"
        "debug = true\n"
        "\n"
        "[server]\n"
        "port = 8080\n"
        "flags = [1, 2]\n"
        "\n"
        "[server.tls]\n"
        "enabled = false\n";

    std::vector<ConfigError> errs;
    Source src = parse_toml(text, &errs);
    CHECK(errs.empty(), "TOML 无解析错误");
    CHECK_STR(src["title"], std::string("mws"), "TOML 顶层字符串");
    CHECK_STR(src["debug"], std::string("true"), "TOML 布尔值");
    CHECK_STR(src["server.port"], std::string("8080"), "TOML 嵌套表");
    CHECK_STR(src["server.flags"], std::string("1,2"), "TOML 标量数组");
    CHECK_STR(src["server.tls.enabled"], std::string("false"), "TOML 多层嵌套表");

    Config cfg(src);
    CHECK(cfg.get_int("server.port", 0) == 8080, "Config 读取 TOML 整数");
    CHECK(cfg.get_bool("server.tls.enabled", true) == false, "Config 读取 TOML 布尔");
}

// ---------------------------------------------------------------------------
static void test_alias() {
    std::printf("test_alias\n");
    Source src;
    src["server.port"] = "9000";
    Config cfg(src);
    cfg.alias("PORT", "server.port");
    CHECK(cfg.get_int("PORT", 1) == 9000, "别名能取到值");
}

// ---------------------------------------------------------------------------
static void test_merge_priority() {
    std::printf("test_merge_priority\n");
    Source low;
    low["A"] = "low";
    low["ONLY_LOW"] = "1";

    Source high;
    high["A"] = "high";

    Config cfg;
    cfg.merge(low);
    cfg.merge(high);

    // 先到先得 -> low 胜出（因为 low 先 merge）
    CHECK_STR(cfg.get_str("A"), std::string("low"), "先 merge 的优先");
    CHECK_STR(cfg.get_str("ONLY_LOW"), std::string("1"), "只在一个来源的键");

    // set() 是覆盖
    cfg.set("A", "forced");
    CHECK_STR(cfg.get_str("A"), std::string("forced"), "set 覆盖");
}

// ---------------------------------------------------------------------------
static void test_validator() {
    std::printf("test_validator\n");
    Source src;
    src["SECRET"] = "0123456789abcdef";   // 16 字符
    src["PORT"] = "8080";
    src["MODE"] = "fast";
    src["TIMEOUT"] = "30";

    Config cfg(src);

    auto r = Validator()
                 .require("SECRET", req_str().min_len(16))
                 .require("PORT", req_int().range(1, 65535))
                 .require("MODE", req_str().one_of({"fast", "slow"}))
                 .optional("TIMEOUT", req_int())
                 .optional_with_default("DEBUG", req_bool(), "false")
                 .run(cfg);

    CHECK(r.ok(), "校验通过");
    CHECK_STR(r.get_str("SECRET"), std::string("0123456789abcdef"), "SECRET");
    CHECK(r.get_int("PORT") == 8080, "PORT");
    CHECK(r.get_bool("DEBUG") == false, "DEBUG 用默认值");

    // ⚠️ RuleKind::Int 的校验用的是 parse_int<int64_t> ——
    //    也就是「校验通过」的值可能超出 int 的 32 位范围。
    //    以前 Result 只有 get_int（32 位），读回来会被静默截断 ——
    //    校验说 OK，读出来是另一个数。
    //    现在补上了 get_int64 / try_int64。
    {
        Source big_src;
        big_src["BIG"] = "9007199254740993";   // 2^53 + 1
        Config big_cfg(big_src);

        auto br = Validator().require("BIG", req_int()).run(big_cfg);
        CHECK(br.ok(), "超出 int 范围的值通过 req_int 校验");
        CHECK(br.get_int64("BIG") == 9007199254740993LL,
              "Result::get_int64 读回完整值（不被截断）");
        CHECK(br.try_int64("BIG").value_or(0) == 9007199254740993LL,
              "Result::try_int64 读回完整值（不被截断）");
    }

    // 失败情况
    Source bad;
    bad["SECRET"] = "short";
    bad["PORT"] = "99999";
    bad["MODE"] = "medium";
    Config cfg2(bad);

    auto r2 = Validator()
                  .require("SECRET", req_str().min_len(16))
                  .require("PORT", req_int().range(1, 65535))
                  .require("MODE", req_str().one_of({"fast", "slow"}))
                  .run(cfg2);

    CHECK(!r2.ok(), "校验失败");
    CHECK(r2.error_count() == 3, "3 个错误");
    CHECK(r2.error_text().find("SECRET") != std::string::npos, "错误含 SECRET");

    // 缺失必填项
    Source empty;
    Config cfg3(empty);
    auto r3 = Validator().require("NOPE", req_str()).run(cfg3);
    CHECK(!r3.ok(), "缺失必填项失败");
    CHECK(r3.error_count() == 1, "1 个错误");

    // 类型不匹配
    Source badtype;
    badtype["N"] = "abc";
    Config cfg4(badtype);
    auto r4 = Validator().require("N", req_int()).run(cfg4);
    CHECK(!r4.ok(), "类型不匹配失败");

    // 可选项缺失不算错
    auto r5 = Validator().optional("NOT_THERE", req_int()).run(cfg);
    CHECK(r5.ok(), "可选项缺失不算错");
}

// ---------------------------------------------------------------------------
static void test_rule_types() {
    std::printf("test_rule_types\n");

    // bool 字面量
    CHECK(req_bool().check("true").has_value() == false, "bool true 通过");
    CHECK(req_bool().check("1").has_value() == false, "bool 1 通过");
    CHECK(req_bool().check("off").has_value() == false, "bool off 通过");
    CHECK(req_bool().check("maybe").has_value() == true, "bool maybe 失败");

    // 长度
    CHECK(req_str().min_len(3).check("abc").has_value() == false, "长度够");
    CHECK(req_str().min_len(3).check("ab").has_value() == true, "长度不够");
    CHECK(req_str().max_len(3).check("abcd").has_value() == true, "长度超");
    CHECK(req_str().min_len(1).max_len(5).check("abc").has_value() == false, "长度区间内");

    // 空字符串
    CHECK(req_str().check("").has_value() == true, "空串失败（默认不允许）");
    CHECK(req_str().allow_empty().check("").has_value() == false, "allow_empty 通过");

    // 范围
    CHECK(req_int().range(1, 10).check("5").has_value() == false, "范围内");
    CHECK(req_int().range(1, 10).check("0").has_value() == true, "范围外");
    CHECK(req_int().range(1, 10).check("11").has_value() == true, "范围外上界");

    // one_of
    CHECK(req_str().one_of({"a", "b"}).check("a").has_value() == false, "one_of 命中");
    CHECK(req_str().one_of({"a", "b"}).check("c").has_value() == true, "one_of 未命中");

    // 自定义错误信息
    auto r = req_int().range(1, 10).message("端口必须在 1-10").check("99");
    CHECK(r.has_value() && *r == "端口必须在 1-10", "自定义错误信息");
}

// ---------------------------------------------------------------------------
static void test_env_source() {
    std::printf("test_env_source\n");
    // 设置一个环境变量再读
#if defined(_WIN32)
    _putenv_s("MWS_TEST_VAR", "hello_env");
#else
    setenv("MWS_TEST_VAR", "hello_env", 1);
#endif
    Source src = env_source();
    auto it = src.find("MWS_TEST_VAR");
    CHECK(it != src.end(), "找到环境变量");
    if (it != src.end()) {
        CHECK_STR(it->second, std::string("hello_env"), "环境变量值");
    }

    Config cfg(src);
    CHECK_STR(cfg.get_str("MWS_TEST_VAR"), std::string("hello_env"), "Config 读环境变量");
}

// ---------------------------------------------------------------------------
static void test_file_dispatch() {
    std::printf("test_file_dispatch\n");
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / "mws_config_from_file_test";
    fs::create_directories(dir);
    { std::ofstream f(dir / "c.json"); f << R"({"server":{"port":8123},"debug":true})"; }
    { std::ofstream f(dir / "c.ini"); f << "[server]\nport=8124\n"; }
    { std::ofstream f(dir / "c.unknown"); f << "x=1\n"; }
    { std::ofstream f(dir / "bad.json"); f << "{oops"; }
    { std::ofstream f(dir / "bad.ini"); f << "no-equals\n"; }
    fs::create_directories(dir / "dir.v1");
    { std::ofstream f(dir / "dir.v1" / "noext"); f << "x=1\n"; }

    std::vector<ConfigError> errors;
    auto j = from_file((dir / "c.json").string(), &errors);
    CHECK(j.ok(), "from_file: json 无错误");
    CHECK(errors.empty(), "from_file: 成功时不写外部 errors");
    CHECK(j.get_int("server.port", 0) == 8123, "from_file: json 嵌套键");
    CHECK(j.get_bool("debug", false), "from_file: json bool");

    auto ini = from_file((dir / "c.ini").string());
    CHECK(ini.ok(), "from_file: ini 无错误");
    CHECK(ini.get_int("server.port", 0) == 8124, "from_file: ini 段内键");

    errors.clear();
    auto unknown = from_file((dir / "c.unknown").string(), &errors);
    CHECK(!unknown.ok(), "from_file: 未知扩展名报错");
    CHECK(errors.size() == 1, "from_file: 未知扩展名写入外部 errors");

    errors.clear();
    auto bad_json = from_file((dir / "bad.json").string(), &errors);
    CHECK(!bad_json.ok(), "from_file: 非法 JSON 报错");
    CHECK(errors.size() == 1, "from_file: JSON 解析错误写入外部 errors");

    errors.clear();
    auto bad_ini = from_file((dir / "bad.ini").string(), &errors);
    CHECK(!bad_ini.ok(), "from_file: 非法 INI 报错");
    CHECK(!errors.empty(), "from_file: INI 解析错误写入外部 errors");

    errors.clear();
    auto noext = from_file((dir / "dir.v1" / "noext").string(), &errors);
    CHECK(!noext.ok(), "from_file: 目录名带点不应被当成扩展名");
    CHECK(errors.size() == 1, "from_file: 无扩展名报一条外部错误");

    errors.clear();
#if defined(_WIN32)
    _putenv_s("MWS_CONFIG_TEST_PRECEDENCE", "from_env");
#else
    setenv("MWS_CONFIG_TEST_PRECEDENCE", "from_env", 1);
#endif
    { std::ofstream f(dir / "precedence.env"); f << "MWS_CONFIG_TEST_PRECEDENCE=from_dotenv\n"; }
    auto precedence = from_env_with_dotenv((dir / "precedence.env").string());
    CHECK_STR(precedence.get_str("MWS_CONFIG_TEST_PRECEDENCE"),
              std::string("from_env"), "from_env_with_dotenv: 环境变量优先于 .env");

    fs::remove_all(dir);
}

// ---------------------------------------------------------------------------
int main() {
    std::printf("=== mws_config.hpp 测试 ===\n");
    test_basic_types();
    test_error_collection();
    test_dotenv_parsing();
    test_ini_parsing();
    test_toml_parsing();
    test_alias();
    test_merge_priority();
    test_validator();
    test_rule_types();
    test_env_source();
    test_file_dispatch();

    std::printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
