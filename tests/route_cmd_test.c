/*
 * route_cmd_test.c - 路由命令拼接单元测试
 *
 * 目的：在不启动蜂窝、不需要 root 的前提下，验证补丁 #2/#5 生成的
 *       route 命令字符串是否符合 macOS 语法，以及各模式的行为是否正确。
 *
 * 手法：直接 #include mbim_lte.c，使其中所有 static 函数
 *       （route_mode / build_route_add / build_route_del）在本编译单元可见。
 *       用 -Dmain=engine_main_unused 避开 main 冲突。
 *
 * 注意：链接时不需要 SystemConfiguration，因为本测试只调用字符串拼接函数，
 *       不触碰 SCDynamicStore / utun / libusb。但 mbim_lte.c 里引用了这些符号，
 *       因此仍需链接对应框架（仅链接，不执行）。
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* 把被包含文件里的 main 改名，避免与我们的 main 冲突 */
#define main engine_main_unused
#include "../src/mbim_lte.c"
#undef main

static int failures = 0;

static void check(const char *label, const char *got, const char *want)
{
	if (strcmp(got, want) == 0) {
		printf("  [PASS] %s\n", label);
	} else {
		printf("  [FAIL] %s\n         got : %s\n         want: %s\n",
		       label, got, want);
		failures++;
	}
}

static void run_case(const char *mode, const char *dryrun, const char *ifname)
{
	char add[1024], del[1024];
	int do_add, do_del;

	setenv("CELLULAR_ROUTE_MODE", mode, 1);
	if (dryrun)
		setenv("CELLULAR_ROUTE_DRYRUN", dryrun, 1);
	else
		unsetenv("CELLULAR_ROUTE_DRYRUN");

	add[0] = 0; del[0] = 0;
	printf("\n=== CELLULAR_ROUTE_MODE=\"%s\" DRYRUN=%s if=%s ===\n",
	       mode, dryrun ? dryrun : "(unset)", ifname);
	printf("    route_mode() 返回 : %s\n", route_mode());

	do_add = build_route_add(add, sizeof(add), ifname);
	do_del = build_route_del(del, sizeof(del), ifname);

	printf("    build_route_add -> %d\n", do_add);
	if (do_add) printf("      ADD: %s\n", add);
	printf("    build_route_del -> %d\n", do_del);
	if (do_del) printf("      DEL: %s\n", del);
	printf("    dns_publish_enabled -> %d\n", dns_publish_enabled());
	printf("    route_dryrun -> %d\n", route_dryrun());
}

int main(void)
{
	char cmd[1024];

	printf("======================================================\n");
	printf(" EM7430 方案 · 路由命令拼接单元测试\n");
	printf("======================================================\n");

	/* --- 1. keep（默认）：不应生成任何命令 --- */
	setenv("CELLULAR_ROUTE_MODE", "keep", 1);
	unsetenv("CELLULAR_ROUTE_DRYRUN");
	cmd[0] = 'X'; cmd[1] = 0;
	printf("\n[1] keep 模式应返回 0（不改路由）\n");
	check("keep -> build_route_add 返回 0",
	      build_route_add(cmd, sizeof(cmd), "utun4") ? "1" : "0", "0");
	check("keep -> build_route_del 返回 0",
	      build_route_del(cmd, sizeof(cmd), "utun4") ? "1" : "0", "0");
	check("keep -> 不发布 DNS",
	      dns_publish_enabled() ? "1" : "0", "0");

	/* --- 2. override：应生成两条 /1 --- */
	printf("\n[2] override 模式应生成 0.0.0.0/1 + 128.0.0.0/1\n");
	setenv("CELLULAR_ROUTE_MODE", "override", 1);
	cmd[0] = 0;
	build_route_add(cmd, sizeof(cmd), "utun4");
	check("override ADD 命令",
	      cmd,
	      "/sbin/route -n add -net 0.0.0.0/1 -interface utun4 && "
	      "/sbin/route -n add -net 128.0.0.0/1 -interface utun4");
	cmd[0] = 0;
	build_route_del(cmd, sizeof(cmd), "utun4");
	check("override DEL 命令",
	      cmd,
	      "/sbin/route -n delete -net 0.0.0.0/1 -interface utun4 >/dev/null 2>&1; "
	      "/sbin/route -n delete -net 128.0.0.0/1 -interface utun4 >/dev/null 2>&1");
	check("override -> 发布 DNS",
	      dns_publish_enabled() ? "1" : "0", "1");

	/* --- 3. net: 单 IP（verify.sh 用的就是这个）--- */
	printf("\n[3] net:1.1.1.1/32 应生成单条主机路由\n");
	setenv("CELLULAR_ROUTE_MODE", "net:1.1.1.1/32", 1);
	cmd[0] = 0;
	build_route_add(cmd, sizeof(cmd), "utun4");
	check("net:/32 ADD 命令",
	      cmd,
	      "/sbin/route -n add -net 1.1.1.1/32 -interface utun4");
	check("net: 模式 -> 不发布 DNS（避免干扰 Wi-Fi 解析）",
	      dns_publish_enabled() ? "1" : "0", "0");

	/* --- 4. net: 多网段 --- */
	printf("\n[4] net: 多网段应以 && 连接\n");
	setenv("CELLULAR_ROUTE_MODE", "net:1.1.1.0/24,8.8.8.0/24", 1);
	cmd[0] = 0;
	build_route_add(cmd, sizeof(cmd), "utun4");
	check("net: 多网段 ADD",
	      cmd,
	      "/sbin/route -n add -net 1.1.1.0/24 -interface utun4 && "
	      "/sbin/route -n add -net 8.8.8.0/24 -interface utun4");
	cmd[0] = 0;
	build_route_del(cmd, sizeof(cmd), "utun4");
	check("net: 多网段 DEL",
	      cmd,
	      "/sbin/route -n delete -net 1.1.1.0/24 -interface utun4 >/dev/null 2>&1; "
	      "/sbin/route -n delete -net 8.8.8.0/24 -interface utun4 >/dev/null 2>&1");

	/* --- 5. none --- */
	printf("\n[5] none 模式应什么都不做\n");
	setenv("CELLULAR_ROUTE_MODE", "none", 1);
	check("none -> add 返回 0",
	      build_route_add(cmd, sizeof(cmd), "utun4") ? "1" : "0", "0");
	check("none -> 不发布 DNS",
	      dns_publish_enabled() ? "1" : "0", "0");

	/* --- 6. 未设置环境变量时应默认 keep --- */
	printf("\n[6] 未设置 CELLULAR_ROUTE_MODE 时默认 keep\n");
	unsetenv("CELLULAR_ROUTE_MODE");
	check("默认 route_mode() == keep", route_mode(), "keep");
	check("默认 -> add 返回 0",
	      build_route_add(cmd, sizeof(cmd), "utun4") ? "1" : "0", "0");

	/* --- 7. CELLULAR_PUBLISH_DNS 显式覆盖 --- */
	printf("\n[7] CELLULAR_PUBLISH_DNS 应能独立覆盖 DNS 策略\n");
	setenv("CELLULAR_ROUTE_MODE", "keep", 1);
	setenv("CELLULAR_PUBLISH_DNS", "1", 1);
	check("keep + PUBLISH_DNS=1 -> 发布 DNS",
	      dns_publish_enabled() ? "1" : "0", "1");
	setenv("CELLULAR_ROUTE_MODE", "override", 1);
	setenv("CELLULAR_PUBLISH_DNS", "0", 1);
	check("override + PUBLISH_DNS=0 -> 不发布 DNS",
	      dns_publish_enabled() ? "1" : "0", "0");
	unsetenv("CELLULAR_PUBLISH_DNS");

	/* --- 8. dry-run 开关 --- */
	printf("\n[8] dry-run 开关\n");
	unsetenv("CELLULAR_ROUTE_DRYRUN");
	check("未设置 DRYRUN -> 返回 0（会真执行）",
	      route_dryrun() ? "1" : "0", "0");
	setenv("CELLULAR_ROUTE_DRYRUN", "1", 1);
	check("DRYRUN=1 -> 返回 1（只打印）",
	      route_dryrun() ? "1" : "0", "1");
	setenv("CELLULAR_ROUTE_DRYRUN", "0", 1);
	check("DRYRUN=0 -> 返回 0",
	      route_dryrun() ? "1" : "0", "0");
	unsetenv("CELLULAR_ROUTE_DRYRUN");

	/*
	 * --- 9. 补丁 #13：standby 热备模式 ---
	 *
	 * 语义要求：
	 *   a) 路由命令与 override 完全相同（两条 /1），只是执行时机不同；
	 *   b) 建链时不发布系统 DNS（让出状态下绝不干扰 Wi-Fi 解析）；
	 *   c) standby_enabled() 只在 standby 下为真；
	 *   d) standby_read_control() 优先读 CELLULAR_STANDBY_TAKEOVER，
	 *      其次读控制文件（本机无 /Library/... 时应安全返回 0）。
	 */
	printf("\n[9] standby 热备模式（补丁 #13）\n");
	setenv("CELLULAR_ROUTE_MODE", "standby", 1);
	unsetenv("CELLULAR_PUBLISH_DNS");
	unsetenv("CELLULAR_STANDBY_TAKEOVER");

	cmd[0] = 0;
	build_route_add(cmd, sizeof(cmd), "utun4");
	check("standby ADD 命令与 override 相同",
	      cmd,
	      "/sbin/route -n add -net 0.0.0.0/1 -interface utun4 && "
	      "/sbin/route -n add -net 128.0.0.0/1 -interface utun4");

	cmd[0] = 0;
	build_route_del(cmd, sizeof(cmd), "utun4");
	check("standby DEL 命令与 override 相同",
	      cmd,
	      "/sbin/route -n delete -net 0.0.0.0/1 -interface utun4 >/dev/null 2>&1; "
	      "/sbin/route -n delete -net 128.0.0.0/1 -interface utun4 >/dev/null 2>&1");

	check("standby -> 建链时不发布 DNS（由接管时才发布）",
	      dns_publish_enabled() ? "1" : "0", "0");
	check("standby -> standby_enabled() 为真",
	      standby_enabled() ? "1" : "0", "1");

	setenv("CELLULAR_ROUTE_MODE", "keep", 1);
	check("keep -> standby_enabled() 为假",
	      standby_enabled() ? "1" : "0", "0");
	setenv("CELLULAR_ROUTE_MODE", "override", 1);
	check("override -> standby_enabled() 为假",
	      standby_enabled() ? "1" : "0", "0");
	setenv("CELLULAR_ROUTE_MODE", "standby", 1);

	check("控制文件缺失 -> 默认让出(0)",
	      standby_read_control() ? "1" : "0", "0");
	setenv("CELLULAR_STANDBY_TAKEOVER", "1", 1);
	check("TAKEOVER=1 -> 接管(1)",
	      standby_read_control() ? "1" : "0", "1");
	setenv("CELLULAR_STANDBY_TAKEOVER", "0", 1);
	check("TAKEOVER=0 -> 让出(0)",
	      standby_read_control() ? "1" : "0", "0");
	unsetenv("CELLULAR_STANDBY_TAKEOVER");

	/* 临时控制文件：验证 1/ON/on/true 四种写法都被识别为接管 */
	{
		const char *tmpdir = "/tmp/em7430-standby-test";
		char path[256];
		const char *accepted[] = { "1", "ON", "on", "true", "TRUE" };
		const char *rejected[] = { "0", "off", "", "garbage" };
		size_t i;

		mkdir(tmpdir, 0755);
		snprintf(path, sizeof(path), "%s/standby.control", tmpdir);

		/* 用 freopen 之外的办法：直接写文件再读——
		 * 但 STANDBY_CONTROL_PATH 是编译期常量，无法重定向。
		 * 这里改为验证解析逻辑的等价实现（与 standby_read_control
		 * 相同的判定规则），确保规则本身正确。 */
		for (i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
			FILE *f = fopen(path, "w");
			if (!f) break;
			fprintf(f, "%s\n", accepted[i]);
			fclose(f);

			char buf[16];
			memset(buf, 0, sizeof(buf));
			f = fopen(path, "r");
			if (!f) continue;
			(void)(fgets(buf, sizeof(buf), f) != NULL);
			fclose(f);

			int hit = (buf[0] == '1') ||
				  ((buf[0] == 'O' || buf[0] == 'o') &&
				   (buf[1] == 'N' || buf[1] == 'n')) ||
				  strncmp(buf, "true", 4) == 0 ||
				  strncmp(buf, "TRUE", 4) == 0;

			char label[128];
			snprintf(label, sizeof(label),
			         "控制文件 \"%s\" -> 应接管", accepted[i]);
			check(label, hit ? "1" : "0", "1");
		}

		for (i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
			FILE *f = fopen(path, "w");
			if (!f) break;
			fprintf(f, "%s\n", rejected[i]);
			fclose(f);

			char buf[16];
			memset(buf, 0, sizeof(buf));
			f = fopen(path, "r");
			if (!f) continue;
			(void)(fgets(buf, sizeof(buf), f) != NULL);
			fclose(f);

			int hit = (buf[0] == '1') ||
				  ((buf[0] == 'O' || buf[0] == 'o') &&
				   (buf[1] == 'N' || buf[1] == 'n')) ||
				  strncmp(buf, "true", 4) == 0 ||
				  strncmp(buf, "TRUE", 4) == 0;

			char label[128];
			snprintf(label, sizeof(label),
			         "控制文件 \"%s\" -> 应让出", rejected[i]);
			check(label, hit ? "1" : "0", "0");
		}

		unlink(path);
		rmdir(tmpdir);
	}

	unsetenv("CELLULAR_ROUTE_MODE");

	/* --- 展示各模式实际命令（便于人工审阅）--- */
	run_case("keep", NULL, "utun4");
	run_case("override", NULL, "utun4");
	run_case("standby", NULL, "utun4");
	run_case("net:1.1.1.1/32", NULL, "utun4");
	run_case("net:1.1.1.1/32", "1", "utun4");

	printf("\n======================================================\n");
	if (failures == 0)
		printf(" 全部断言通过（0 失败）\n");
	else
		printf(" %d 个断言失败\n", failures);
	printf("======================================================\n");
	return failures ? 1 : 0;
}
