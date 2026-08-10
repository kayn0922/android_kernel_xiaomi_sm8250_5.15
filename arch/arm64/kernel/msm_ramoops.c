// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm bootloader-reserved ramoops support.
 *
 * The Xiaomi ABL reserves 4MB at 0xB0000000 (cmdline ramoops_memreserve=4M)
 * for pstore/ramoops. Upstream 5.15 has no ramoops_memreserve parser, so
 * register the ramoops platform device here with the same address so that
 * panic/console logs survive reboots and can be read from the stock
 * recovery (which has CAF ramoops support at the same address).
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pm_domain.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/workqueue.h>
#include <linux/pstore_ram.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/fdtable.h>
#include <linux/file.h>

extern int panic_timeout;

#define MSM_RAMOOPS_ADDR	0xb0000000UL
#define MSM_RAMOOPS_SIZE	0x400000UL

/* 实验 #122:禁用 pstore console + pmsg(console_size=0, pmsg_size=0)。
 * #121 观察:39.706s vold 写 pmsg 触发 WARNING(persistent_ram_update_user,
 * bytes>INT_MAX = prz 结构被内存破坏!),之后(39.71s)workqueue 停。
 * 本版本验证:pmsg 区禁用后(vold 不再写 pmsg)系统是否还 39.7s 停。 */
/* 实验 #119(历史):禁用 pstore console(console_size=0)。
 * #118 观察:滚动落盘(console 驱动!)10.07s 后停(console_sem
 * 死锁!),但 logbuf 继续到 39.88s(35s 落盘!)。修好 console 死锁
 * 后滚动落盘(不依赖定时器!)能持续拿到 39.9s 后的日志。
 * 本版本禁 pstore console,验证 console 死锁是否由它引起。 */
static struct ramoops_platform_data msm_ramoops_data = {
	.mem_address	= MSM_RAMOOPS_ADDR,
	.mem_size	= MSM_RAMOOPS_SIZE,
	.record_size	= 0x20000,
	.console_size	= 0x100000,
	.pmsg_size	= 0x100000,
};

static struct platform_device msm_ramoops_pdev = {
	.name		= "ramoops",
	.dev = {
		.platform_data = &msm_ramoops_data,
	},
};

static int __init msm_ramoops_pdev_init(void)
{
	/* 实验 #176:开机清空 ramoops 区。旧 PRZ header(上次 panic 写
	 * 一半留下的垃圾 size/start)会让 pstore 挂载时 persistent_ram_
	 * save_old 越界 memcpy_fromio(KASAN: slab-out-of-bounds,~72s),
	 * 越界写可能破坏页表 → shmbridge 线性映射 PTE 变垃圾 → qseecomd
	 * memset 崩(79s panic)。清掉后无旧记录可读,save_old 直接跳过。
	 * 代价:跨重启的旧日志没了 —— 当前阶段靠本次实时写入收集日志。 */
	{
		void *v = memremap(MSM_RAMOOPS_ADDR, MSM_RAMOOPS_SIZE,
				   MEMREMAP_WB);
		if (v) {
			memset(v, 0, MSM_RAMOOPS_SIZE);
			memunmap(v);
			pr_info("ramoops: cleared 0x%lx @0x%lx\n",
				MSM_RAMOOPS_SIZE, MSM_RAMOOPS_ADDR);
		}
	}
	memblock_reserve(MSM_RAMOOPS_ADDR, MSM_RAMOOPS_SIZE);

	/* CONFIG_PANIC_TIMEOUT=-1:panic 后挂死不重启;必须设 >0 */
	panic_timeout = 5;
	return platform_device_register(&msm_ramoops_pdev);
}
core_initcall(msm_ramoops_pdev_init);

/* 临时调试:从 5.15 内核视角 dump 关键设备树节点 */
static int __init dbg_dump_dt_nodes(void)
{
	const char *paths[] = {
		"/soc/qcom,gcc@100000",
		"/soc/rsc@18200000/qcom,rpmhclk",
		"/soc/rsc@18200000/pm8150-rpmh-regulators",
		"/soc/clocks/sleep-clk",
		"/soc/ufshc@1d84000",
		"/soc/ufsphy_mem@1d87000",
		"/soc/ssusb@a600000",
		"/soc/hsphy@88e3000",
		"/soc/ssphy@88e8000",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(paths); i++) {
		struct device_node *np = of_find_node_by_path(paths[i]);
		if (np) {
			const char *compat = of_get_property(np, "compatible", NULL);
			(void)of_get_property(np, "status", NULL);
			{
				struct platform_device *pdev =
					of_find_device_by_node(np);
				struct property *pd =
					of_find_property(np, "power-domains", NULL);
				/* 注意:不在这里 device_attach/dev_pm_domain_attach —
				 * 强制 attach 有副作用,真机上导致 panic(重启循环)。
				 * probe 状态从正常流程的日志观察。 */
				pr_info("DBG-DT %s: compat=%s pdev=%s driver=%s attach=SKIP pd=%s\n",
					paths[i], compat ? compat : "?",
					pdev ? dev_name(&pdev->dev) : "NONE",
					pdev && pdev->dev.driver ?
					pdev->dev.driver->name : "NO-DRIVER",
					pd ? "YES" : "no");
				/* dump merged clocks + clock-names */
				{
					struct property *clkp = of_find_property(np, "clocks", NULL);
					const char *cn = of_get_property(np, "clock-names", NULL);
					if (clkp) {
						u32 *cells = clkp->value;
						int n = clkp->length / 4;
						int j;
						char buf[256] = "";
						for (j = 0; j < n && j < 24; j++) {
							char tmp[16];
							snprintf(tmp, sizeof(tmp), "%s%x",
								 j ? "," : "", be32_to_cpu(cells[j]));
							strlcat(buf, tmp, sizeof(buf));
						}
						pr_info("DBG-DT %s: clocks[%d]=%s names=%s\n",
							paths[i], n, buf, cn ? cn : "none");
					} else {
						pr_info("DBG-DT %s: no clocks prop names=%s\n",
							paths[i], cn ? cn : "none");
					}
				}
				/* dump power-domains + supply phandle cells */
				{
					const char *props[] = {
						"power-domains", "#power-domain-cells",
						"vcc-supply", "vccq-supply",
						"vccq2-supply", "vdda-phy-supply",
						"vdda-pll-supply", "qcom,vddp-ref-clk-supply",
						"qcom,vccq-parent-supply", "vdd-hba-supply",
					};
					int pi;
					for (pi = 0; pi < ARRAY_SIZE(props); pi++) {
						struct property *pp =
							of_find_property(np, props[pi], NULL);
						if (pp) {
							u32 *cells = pp->value;
							int n = pp->length / 4;
							int j;
							char buf[128] = "";
							for (j = 0; j < n && j < 8; j++) {
								char tmp[16];
								snprintf(tmp, sizeof(tmp), "%s%x",
									 j ? "," : "",
									 be32_to_cpu(cells[j]));
								strlcat(buf, tmp, sizeof(buf));
							}
							pr_info("DBG-DT %s: %s[%d]=%s\n",
								paths[i], props[pi], n, buf);
						}
					}
				}
			}
		} else {
			pr_info("DBG-DT %s: NOT FOUND\n", paths[i]);
		}
	}
	/* 也打印 rsc 节点的 dev 绑定(它 probe 了,应该有 dev) */
	{
		struct device_node *rsc = of_find_node_by_path("/soc/rsc@18200000");
		pr_info("DBG-DT rsc: pdev=%s\n",
			rsc && of_find_device_by_node(rsc) ?
			dev_name(&of_find_device_by_node(rsc)->dev) : "NONE");
	}
	return 0;
}
late_initcall(dbg_dump_dt_nodes);

/* ============ DBG(#192): dump keymaster/qseecomd process state ============
 * keymaster HAL starts but never touches /dev/qseecom (no LOAD_APP) and
 * shows no logcat — it is stuck in userspace init. No adb (adbd starts
 * only after post-fs-data, which is blocked by this deadlock), so dump the
 * wait-channel of the keymaster/qseecomd tasks from the kernel: wchan()
 * tells us which syscall it is blocked in (binder read? poll? property?).
 */
static int dbg_proc_dump_count;
static void dbg_proc_dump_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(dbg_proc_dump_work, dbg_proc_dump_fn);

static void dbg_proc_dump_fn(struct work_struct *work)
{
	struct task_struct *p, *t;

	rcu_read_lock();
	for_each_process(p) {
		if (strstr(p->comm, "keymaster") || strstr(p->comm, "qseecomd") ||
		    strstr(p->comm, "vold") || strstr(p->comm, "keystore") ||
		    strstr(p->comm, "android.hardwar") ||
		    strstr(p->comm, "vendor.qti.hard")) {
			pr_info("DBG-PROC: %s pid=%d state=%c wchan=%pS\n",
				p->comm, p->pid, task_state_to_char(p),
				(void *)get_wchan(p));
			/* dump all threads of keymaster HAL (comm truncated
			 * to 15 chars = "android.hardwar") */
			if (strstr(p->comm, "android.hardwar")) {
				struct files_struct *files = p->files;
				unsigned int fd;

				for_each_thread(p, t) {
					pr_info("DBG-PROC:   thr %s tid=%d state=%c wchan=%pS\n",
						t->comm, t->pid,
						task_state_to_char(t),
						(void *)get_wchan(t));
				}
				/* what files/sockets does it hold open? this shows
				 * what the HAL is waiting on (qseecom fd? a unix
				 * socket? a property file?) */
				if (files) {
					spin_lock(&files->file_lock);
					for (fd = 0; fd < files_fdtable(files)->max_fds;
					     fd++) {
						struct file *f = files_lookup_fd_locked(files, fd);
						if (f && f->f_path.dentry &&
						    f->f_path.dentry->d_name.name) {
							pr_info("DBG-PROC:   fd%d=%s\n",
								fd, f->f_path.dentry->d_name.name);
						}
					}
					spin_unlock(&files->file_lock);
				}
			}
		}
	}
	rcu_read_unlock();

	if (++dbg_proc_dump_count < 20)
		schedule_delayed_work(&dbg_proc_dump_work, 10 * HZ);
}

static int __init dbg_proc_dump_init(void)
{
	schedule_delayed_work(&dbg_proc_dump_work, 30 * HZ);
	return 0;
}
late_initcall(dbg_proc_dump_init);

