// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung HyPer HAL compatibility nodes for MediaTek 4.19 kernels.
 *
 * One UI's HyPer HAL (vendor.samsung.hardware.hyper-service) drives its
 * performance resources through sysfs/procfs nodes of Samsung kernels.
 * A MediaTek kernel has none of them, so most HyPer hints did nothing.
 * Provide the nodes and map them onto what this kernel has:
 *
 *   /sys/power/cpufreq_{min,max}_limit, cpufreq_table     cpufreq policy limits
 *   /sys/devices/system/cpu/cpufreq_limit/over_limit       cpufreq max limit
 *   /sys/kernel/gpu/gpu_{min,max}_clock, gpu_freq_table    Mali devfreq limits
 *   /sys/class/input_booster/...                           touch boost
 *   /sys/module/task_turbo/parameters/{feats,turbo_pid}    per-task uclamp.min
 *   /proc/sys/vm/kswapd_perftune_cpumask                   kswapd affinity
 *
 * Nodes without an equivalent here (sched_ctl, sec_mm, sec_os_ctrl,
 * perfserv_ta_uclamp_min) only keep the written value.
 */

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/devfreq.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/kobject.h>
#include <linux/mmzone.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/sysctl.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <uapi/linux/sched/types.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "task_turbo."

static DEFINE_MUTEX(hc_lock);

/* ------------------------------------------------------------------ CPU */

/* kHz; <= 0 means no request */
static int cpu_min_limit = -1;
static int cpu_max_limit = -1;
static int cpu_over_limit = -1;
static int ib_cpu_min;		/* input booster vote */

#define HC_MAX_FREQS 64
static unsigned int hc_freqs[HC_MAX_FREQS];
static int hc_nfreqs;

/* One min and one max freq_qos request per cpufreq policy. */
#define HC_MAX_POLICIES 4
static struct cpufreq_policy *hc_pol[HC_MAX_POLICIES];
static struct freq_qos_request hc_min_req[HC_MAX_POLICIES];
static struct freq_qos_request hc_max_req[HC_MAX_POLICIES];
static int hc_npol;

static int hc_cmp_desc(const void *a, const void *b)
{
	unsigned int x = *(const unsigned int *)a, y = *(const unsigned int *)b;

	return x < y ? 1 : (x > y ? -1 : 0);
}

/* Call with hc_lock held. Policies exist from boot and are never freed. */
static void hc_init_policies(void)
{
	struct cpufreq_frequency_table *pos;
	struct cpufreq_policy *p;
	unsigned int cpu, i;
	int n = 0;

	if (hc_npol)
		return;
	for_each_possible_cpu(cpu) {
		p = cpufreq_cpu_get(cpu);
		if (!p)
			continue;
		for (i = 0; i < hc_npol; i++)
			if (hc_pol[i] == p)
				break;
		if (i < hc_npol || hc_npol == HC_MAX_POLICIES) {
			cpufreq_cpu_put(p);
			continue;
		}
		/* Keep the reference for the requests' lifetime. */
		hc_pol[hc_npol] = p;
		freq_qos_add_request(&p->constraints, &hc_min_req[hc_npol],
				     FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE);
		freq_qos_add_request(&p->constraints, &hc_max_req[hc_npol],
				     FREQ_QOS_MAX, FREQ_QOS_MAX_DEFAULT_VALUE);
		hc_npol++;
		if (!p->freq_table)
			continue;
		cpufreq_for_each_valid_entry(pos, p->freq_table) {
			for (i = 0; i < n; i++)
				if (hc_freqs[i] == pos->frequency)
					break;
			if (i == n && n < HC_MAX_FREQS)
				hc_freqs[n++] = pos->frequency;
		}
	}
	sort(hc_freqs, n, sizeof(hc_freqs[0]), hc_cmp_desc, NULL);
	hc_nfreqs = n;
}

/* Call with hc_lock held. */
static void hc_apply_cpu(void)
{
	int lo = max(cpu_min_limit, ib_cpu_min);
	int hi = 0, i;

	if (cpu_max_limit > 0)
		hi = cpu_max_limit;
	if (cpu_over_limit > 0 && (!hi || cpu_over_limit < hi))
		hi = cpu_over_limit;

	hc_init_policies();
	for (i = 0; i < hc_npol; i++) {
		/* A cluster that cannot reach the request runs at its top. */
		freq_qos_update_request(&hc_min_req[i], lo > 0 ?
			min_t(unsigned int, lo, hc_pol[i]->cpuinfo.max_freq) :
			FREQ_QOS_MIN_DEFAULT_VALUE);
		freq_qos_update_request(&hc_max_req[i], hi > 0 ?
			max_t(unsigned int, hi, hc_pol[i]->cpuinfo.min_freq) :
			FREQ_QOS_MAX_DEFAULT_VALUE);
	}
}

static ssize_t hc_show_cpu_table(char *buf)
{
	ssize_t len = 0;
	int i;

	mutex_lock(&hc_lock);
	hc_init_policies();
	for (i = 0; i < hc_nfreqs; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%u ", hc_freqs[i]);
	mutex_unlock(&hc_lock);
	if (len)
		buf[len - 1] = '\n';
	return len;
}

static ssize_t hc_store_limit(int *slot, const char *buf, size_t count)
{
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;
	mutex_lock(&hc_lock);
	*slot = val > 0 ? val : -1;
	hc_apply_cpu();
	mutex_unlock(&hc_lock);
	return count;
}

#define HC_LIMIT_ATTR(_name, _slot)					\
static ssize_t _name##_show(struct kobject *k,				\
			    struct kobj_attribute *a, char *buf)	\
{									\
	return sprintf(buf, "%d\n", READ_ONCE(_slot));			\
}									\
static ssize_t _name##_store(struct kobject *k,				\
			     struct kobj_attribute *a,			\
			     const char *buf, size_t count)		\
{									\
	return hc_store_limit(&_slot, buf, count);			\
}									\
static struct kobj_attribute _name##_attr = __ATTR_RW(_name)

HC_LIMIT_ATTR(cpufreq_min_limit, cpu_min_limit);
HC_LIMIT_ATTR(cpufreq_max_limit, cpu_max_limit);
HC_LIMIT_ATTR(over_limit, cpu_over_limit);

static ssize_t cpufreq_table_show(struct kobject *k, struct kobj_attribute *a,
				  char *buf)
{
	return hc_show_cpu_table(buf);
}
static struct kobj_attribute cpufreq_table_attr = __ATTR_RO(cpufreq_table);

static struct attribute *hc_power_attrs[] = {
	&cpufreq_min_limit_attr.attr,
	&cpufreq_max_limit_attr.attr,
	&cpufreq_table_attr.attr,
	NULL,
};
static const struct attribute_group hc_power_group = {
	.attrs = hc_power_attrs,
};

static struct attribute *hc_cpufreq_limit_attrs[] = {
	&over_limit_attr.attr,
	&cpufreq_table_attr.attr,
	NULL,
};
static const struct attribute_group hc_cpufreq_limit_group = {
	.attrs = hc_cpufreq_limit_attrs,
};

/* ------------------------------------------------------------------ GPU */

/* drivers/devfreq/governor.h is private to drivers/devfreq. */
extern int update_devfreq(struct devfreq *devfreq);

static struct devfreq *hc_gpu_df;
static int gpu_min_clock = -1, gpu_max_clock = -1;	/* kHz */

static int hc_match_devfreq(struct device *dev, void *data)
{
	return dev->class && !strcmp(dev->class->name, "devfreq");
}

static int hc_match_mali(struct device *dev, void *data)
{
	return strstr(dev_name(dev), "mali") != NULL;
}

/* Call with hc_lock held. The Mali driver may probe late, look up lazily. */
static struct devfreq *hc_gpu_devfreq(void)
{
	struct device *mali, *child;

	if (hc_gpu_df)
		return hc_gpu_df;
	mali = bus_find_device(&platform_bus_type, NULL, NULL, hc_match_mali);
	if (!mali)
		return NULL;
	child = device_find_child(mali, NULL, hc_match_devfreq);
	put_device(mali);
	if (!child)
		return NULL;
	/* Keep the reference: the Mali devfreq lives as long as the GPU. */
	hc_gpu_df = container_of(child, struct devfreq, dev);
	return hc_gpu_df;
}

static ssize_t gpu_freq_table_show(struct kobject *k, struct kobj_attribute *a,
				   char *buf)
{
	struct devfreq *df;
	unsigned long f[32];
	ssize_t len = 0;
	int i, n = 0;

	mutex_lock(&hc_lock);
	df = hc_gpu_devfreq();
	if (df && df->profile && df->profile->freq_table) {
		n = min_t(int, df->profile->max_state, ARRAY_SIZE(f));
		for (i = 0; i < n; i++)
			f[i] = df->profile->freq_table[i] / 1000;
	}
	mutex_unlock(&hc_lock);
	if (!n)
		return -ENODEV;

	/* Samsung lists the GPU table from the highest frequency down. */
	if (n > 1 && f[0] < f[n - 1])
		for (i = 0; i < n / 2; i++)
			swap(f[i], f[n - 1 - i]);
	for (i = 0; i < n; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%lu ", f[i]);
	buf[len - 1] = '\n';
	return len;
}
static struct kobj_attribute gpu_freq_table_attr = __ATTR_RO(gpu_freq_table);

static ssize_t hc_store_gpu(bool is_min, const char *buf, size_t count)
{
	struct devfreq *df;
	unsigned long hz;
	int val, ret = count;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;
	mutex_lock(&hc_lock);
	df = hc_gpu_devfreq();
	if (!df) {
		ret = -ENODEV;
		goto out;
	}
	hz = val > 0 ? (unsigned long)val * 1000 : 0;
	mutex_lock(&df->lock);
	if (is_min) {
		gpu_min_clock = val > 0 ? val : -1;
		df->min_freq = hz ? hz : df->scaling_min_freq;
		if (df->max_freq && df->min_freq > df->max_freq)
			df->min_freq = df->max_freq;
	} else {
		gpu_max_clock = val > 0 ? val : -1;
		df->max_freq = hz ? hz : df->scaling_max_freq;
		if (df->min_freq > df->max_freq)
			df->max_freq = df->min_freq;
	}
	update_devfreq(df);
	mutex_unlock(&df->lock);
out:
	mutex_unlock(&hc_lock);
	return ret;
}

static ssize_t gpu_min_clock_show(struct kobject *k, struct kobj_attribute *a,
				  char *buf)
{
	return sprintf(buf, "%d\n", gpu_min_clock);
}
static ssize_t gpu_min_clock_store(struct kobject *k, struct kobj_attribute *a,
				   const char *buf, size_t count)
{
	return hc_store_gpu(true, buf, count);
}
static struct kobj_attribute gpu_min_clock_attr = __ATTR_RW(gpu_min_clock);

static ssize_t gpu_max_clock_show(struct kobject *k, struct kobj_attribute *a,
				  char *buf)
{
	return sprintf(buf, "%d\n", gpu_max_clock);
}
static ssize_t gpu_max_clock_store(struct kobject *k, struct kobj_attribute *a,
				   const char *buf, size_t count)
{
	return hc_store_gpu(false, buf, count);
}
static struct kobj_attribute gpu_max_clock_attr = __ATTR_RW(gpu_max_clock);

static struct attribute *hc_gpu_attrs[] = {
	&gpu_freq_table_attr.attr,
	&gpu_min_clock_attr.attr,
	&gpu_max_clock_attr.attr,
	NULL,
};
static const struct attribute_group hc_gpu_group = {
	.attrs = hc_gpu_attrs,
};

/* -------------------------------------------------------- input booster */

/* "<cpu min kHz> <ms>"; the head runs on touch down, then the tail. */
static unsigned int ib_head_khz = 1295000, ib_head_ms = 100;
static unsigned int ib_tail_khz = 1066000, ib_tail_ms = 200;
static int ib_level = 1;
static int ib_mode_state;

static void ib_stage_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(ib_stage_work, ib_stage_fn);
static int ib_stage;	/* 0 idle, 1 head, 2 tail */
static DEFINE_MUTEX(ib_lock);	/* serializes the two works below */

static void ib_set(int khz)
{
	mutex_lock(&hc_lock);
	ib_cpu_min = khz;
	hc_apply_cpu();
	mutex_unlock(&hc_lock);
}

static void ib_stage_fn(struct work_struct *w)
{
	mutex_lock(&ib_lock);
	if (delayed_work_pending(&ib_stage_work)) {
		/* A new touch re-armed us while we waited for the lock. */
	} else if (ib_stage == 1 && ib_tail_ms) {
		ib_stage = 2;
		ib_set(ib_tail_khz);
		schedule_delayed_work(&ib_stage_work,
				      msecs_to_jiffies(ib_tail_ms));
	} else {
		ib_stage = 0;
		ib_set(0);
	}
	mutex_unlock(&ib_lock);
}

static void ib_kick_fn(struct work_struct *w)
{
	mutex_lock(&ib_lock);
	if (ib_stage != 1)
		ib_set(ib_head_khz);
	ib_stage = 1;
	mod_delayed_work(system_wq, &ib_stage_work,
			 msecs_to_jiffies(ib_head_ms));
	mutex_unlock(&ib_lock);
}
static DECLARE_WORK(ib_kick_work, ib_kick_fn);

static void ib_event(struct input_handle *h, unsigned int type,
		     unsigned int code, int value)
{
	bool down = (type == EV_KEY && code == BTN_TOUCH && value == 1) ||
		    (type == EV_ABS && code == ABS_MT_TRACKING_ID && value >= 0);

	if (down && READ_ONCE(ib_level) > 0 && ib_head_ms)
		queue_work(system_highpri_wq, &ib_kick_work);
}

static int ib_connect(struct input_handler *handler, struct input_dev *dev,
		      const struct input_device_id *id)
{
	struct input_handle *h;
	int ret;

	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->dev = dev;
	h->handler = handler;
	h->name = "input_booster";
	ret = input_register_handle(h);
	if (ret)
		goto err_free;
	ret = input_open_device(h);
	if (ret)
		goto err_unreg;
	return 0;
err_unreg:
	input_unregister_handle(h);
err_free:
	kfree(h);
	return ret;
}

static void ib_disconnect(struct input_handle *h)
{
	input_close_device(h);
	input_unregister_handle(h);
	kfree(h);
}

static const struct input_device_id ib_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			 INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			    BIT_MASK(ABS_MT_POSITION_X) },
	},
	{ },
};

static struct input_handler ib_handler = {
	.event = ib_event,
	.connect = ib_connect,
	.disconnect = ib_disconnect,
	.name = "input_booster",
	.id_table = ib_ids,
};

static ssize_t ib_show_pair(char *buf, unsigned int khz, unsigned int ms)
{
	return sprintf(buf, "%u %u\n", khz, ms);
}

static ssize_t ib_store_pair(unsigned int *khz, unsigned int *ms,
			     const char *buf, size_t count)
{
	unsigned int f, t;

	if (sscanf(buf, "%u %u", &f, &t) != 2 || t > 5000)
		return -EINVAL;
	*khz = f;
	*ms = t;
	return count;
}

static ssize_t head_show(struct device *d, struct device_attribute *a,
			 char *buf)
{
	return ib_show_pair(buf, ib_head_khz, ib_head_ms);
}
static ssize_t head_store(struct device *d, struct device_attribute *a,
			  const char *buf, size_t count)
{
	return ib_store_pair(&ib_head_khz, &ib_head_ms, buf, count);
}
static DEVICE_ATTR_RW(head);

static ssize_t tail_show(struct device *d, struct device_attribute *a,
			 char *buf)
{
	return ib_show_pair(buf, ib_tail_khz, ib_tail_ms);
}
static ssize_t tail_store(struct device *d, struct device_attribute *a,
			  const char *buf, size_t count)
{
	return ib_store_pair(&ib_tail_khz, &ib_tail_ms, buf, count);
}
static DEVICE_ATTR_RW(tail);

static ssize_t level_show(struct device *d, struct device_attribute *a,
			  char *buf)
{
	return sprintf(buf, "%d\n", ib_level);
}
static ssize_t level_store(struct device *d, struct device_attribute *a,
			   const char *buf, size_t count)
{
	int v;

	if (kstrtoint(buf, 10, &v))
		return -EINVAL;
	WRITE_ONCE(ib_level, v);
	return count;
}
static DEVICE_ATTR_RW(level);

static struct attribute *ib_touch_attrs[] = {
	&dev_attr_head.attr,
	&dev_attr_tail.attr,
	&dev_attr_level.attr,
	NULL,
};
ATTRIBUTE_GROUPS(ib_touch);

static ssize_t ib_mode_state_show(struct class *c, struct class_attribute *a,
				  char *buf)
{
	return sprintf(buf, "%d\n", ib_mode_state);
}
static ssize_t ib_mode_state_store(struct class *c, struct class_attribute *a,
				   const char *buf, size_t count)
{
	int v;

	if (kstrtoint(buf, 10, &v))
		return -EINVAL;
	ib_mode_state = v;
	return count;
}
static CLASS_ATTR_RW(ib_mode_state);

/* ------------------------------------------------------------ task_turbo */

#define TT_MAX 8
static int tt_feats;
static pid_t tt_pids[TT_MAX];
static unsigned int tt_util_min = 256;	/* 25% */

static void tt_set_uclamp(pid_t pid, unsigned int util)
{
	struct sched_attr attr = {
		.size = sizeof(attr),
		.sched_flags = SCHED_FLAG_KEEP_PARAMS |
			       SCHED_FLAG_UTIL_CLAMP_MIN,
		.sched_util_min = util,
	};
	struct task_struct *p = find_get_task_by_vpid(pid);

	if (!p)
		return;
	attr.sched_policy = p->policy;
	attr.sched_nice = task_nice(p);
	attr.sched_priority = p->rt_priority;
	sched_setattr_nocheck(p, &attr);
	put_task_struct(p);
}

/* Call with hc_lock held. */
static void tt_clear_all(void)
{
	int i;

	for (i = 0; i < TT_MAX; i++) {
		if (tt_pids[i])
			tt_set_uclamp(tt_pids[i], 0);
		tt_pids[i] = 0;
	}
}

static int tt_feats_set(const char *val, const struct kernel_param *kp)
{
	int v, ret = kstrtoint(val, 0, &v);

	if (ret)
		return ret;
	mutex_lock(&hc_lock);
	tt_feats = v;
	if (!v)
		tt_clear_all();
	mutex_unlock(&hc_lock);
	return 0;
}

static int tt_feats_get(char *buf, const struct kernel_param *kp)
{
	return sprintf(buf, "%d\n", tt_feats);
}

static const struct kernel_param_ops tt_feats_ops = {
	.set = tt_feats_set,
	.get = tt_feats_get,
};
module_param_cb(feats, &tt_feats_ops, NULL, 0664);

/* pid > 0 boosts the task, -pid releases it, 0 releases all. */
static int tt_pid_set(const char *val, const struct kernel_param *kp)
{
	int v, i, free = -1, ret = kstrtoint(val, 0, &v);

	if (ret)
		return ret;
	mutex_lock(&hc_lock);
	if (!v) {
		tt_clear_all();
	} else if (v < 0) {
		for (i = 0; i < TT_MAX; i++)
			if (tt_pids[i] == -v) {
				tt_set_uclamp(-v, 0);
				tt_pids[i] = 0;
			}
	} else if (tt_feats) {
		for (i = 0; i < TT_MAX; i++) {
			if (tt_pids[i] == v)
				goto out;
			if (!tt_pids[i] && free < 0)
				free = i;
		}
		if (free < 0) {
			/* Full: drop the oldest slot. */
			tt_set_uclamp(tt_pids[0], 0);
			memmove(&tt_pids[0], &tt_pids[1],
				sizeof(tt_pids[0]) * (TT_MAX - 1));
			free = TT_MAX - 1;
		}
		tt_pids[free] = v;
		tt_set_uclamp(v, tt_util_min);
	}
out:
	mutex_unlock(&hc_lock);
	return 0;
}

static int tt_pid_get(char *buf, const struct kernel_param *kp)
{
	ssize_t len = 0;
	int i;

	mutex_lock(&hc_lock);
	for (i = 0; i < TT_MAX; i++)
		if (tt_pids[i])
			len += sprintf(buf + len, "%d ", tt_pids[i]);
	mutex_unlock(&hc_lock);
	len += sprintf(buf + len, "\n");
	return len;
}

static const struct kernel_param_ops tt_pid_ops = {
	.set = tt_pid_set,
	.get = tt_pid_get,
};
module_param_cb(turbo_pid, &tt_pid_ops, NULL, 0664);

/* --------------------------------------------------------- value holders */

#define HC_INT_ATTR(_name)						\
static int hc_##_name;							\
static ssize_t _name##_show(struct kobject *k,				\
			    struct kobj_attribute *a, char *buf)	\
{									\
	return sprintf(buf, "%d\n", hc_##_name);			\
}									\
static ssize_t _name##_store(struct kobject *k,				\
			     struct kobj_attribute *a,			\
			     const char *buf, size_t count)		\
{									\
	if (kstrtoint(buf, 10, &hc_##_name))				\
		return -EINVAL;						\
	return count;							\
}									\
static struct kobj_attribute _name##_attr = __ATTR_RW(_name)

HC_INT_ATTR(sched_prio_control);
HC_INT_ATTR(sched_prio_sensitive);
HC_INT_ATTR(gas_for_ta);
HC_INT_ATTR(am_app_launch);
HC_INT_ATTR(migrate_os);

static struct attribute *hc_sched_ctl_attrs[] = {
	&sched_prio_control_attr.attr,
	&sched_prio_sensitive_attr.attr,
	&gas_for_ta_attr.attr,
	NULL,
};
static const struct attribute_group hc_sched_ctl_group = {
	.attrs = hc_sched_ctl_attrs,
};

/* ------------------------------------------------------- kswapd cpumask */

static int kswapd_cpumask;

static int kswapd_cpumask_handler(struct ctl_table *table, int write,
				  void __user *buffer, size_t *lenp,
				  loff_t *ppos)
{
	struct cpumask mask;
	pg_data_t *pgdat;
	int cpu, ret;

	mutex_lock(&hc_lock);
	ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
	if (ret || !write)
		goto out;
	cpumask_clear(&mask);
	for_each_possible_cpu(cpu)
		if (cpu < 31 && (kswapd_cpumask & (1 << cpu)))
			cpumask_set_cpu(cpu, &mask);
	if (cpumask_empty(&mask) || !cpumask_intersects(&mask, cpu_online_mask))
		cpumask_copy(&mask, cpu_possible_mask);
	for_each_online_pgdat(pgdat)
		if (pgdat->kswapd)
			set_cpus_allowed_ptr(pgdat->kswapd, &mask);
out:
	mutex_unlock(&hc_lock);
	return ret;
}

static int hc_zero;
static int hc_mask_max = 255;

static struct ctl_table hc_vm_table[] = {
	{
		.procname	= "kswapd_perftune_cpumask",
		.data		= &kswapd_cpumask,
		.maxlen		= sizeof(int),
		.mode		= 0666,
		.proc_handler	= kswapd_cpumask_handler,
		.extra1		= &hc_zero,
		.extra2		= &hc_mask_max,
	},
	{ }
};

/* ------------------------------------------- perfserv_ta_uclamp_min */

static int ta_uclamp_min;

static int ta_uclamp_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", ta_uclamp_min);
	return 0;
}

static int ta_uclamp_open(struct inode *inode, struct file *file)
{
	return single_open(file, ta_uclamp_show, NULL);
}

static ssize_t ta_uclamp_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	int v, ret = kstrtoint_from_user(ubuf, count, 10, &v);

	if (ret)
		return ret;
	ta_uclamp_min = clamp(v, 0, 100);
	return count;
}

static const struct file_operations ta_uclamp_fops = {
	.open		= ta_uclamp_open,
	.read		= seq_read,
	.write		= ta_uclamp_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/* ------------------------------------------------------------------ init */

static struct class *ib_class;

static struct kobject *hc_kobj(const char *name, struct kobject *parent)
{
	struct kobject *k = kobject_create_and_add(name, parent);

	if (!k)
		pr_err("hyper_compat: cannot create %s\n", name);
	return k;
}

static int __init hyper_compat_init(void)
{
	struct kobject *cpu_root = &cpu_subsys.dev_root->kobj;
	struct kobject *k;
	struct proc_dir_entry *pe;
	struct device *touch;

	if (sysfs_create_group(power_kobj, &hc_power_group))
		pr_err("hyper_compat: /sys/power nodes failed\n");

	k = hc_kobj("cpufreq_limit", cpu_root);
	if (k && sysfs_create_group(k, &hc_cpufreq_limit_group))
		pr_err("hyper_compat: cpufreq_limit nodes failed\n");

	k = hc_kobj("sched_ctl", cpu_root);
	if (k && sysfs_create_group(k, &hc_sched_ctl_group))
		pr_err("hyper_compat: sched_ctl nodes failed\n");

	k = hc_kobj("sec_os_ctrl", cpu_root->parent);
	if (k && sysfs_create_file(k, &migrate_os_attr.attr))
		pr_err("hyper_compat: sec_os_ctrl node failed\n");

	k = hc_kobj("gpu", kernel_kobj);
	if (k && sysfs_create_group(k, &hc_gpu_group))
		pr_err("hyper_compat: gpu nodes failed\n");

	k = hc_kobj("sec_mm", kernel_kobj);
	if (k && sysfs_create_file(k, &am_app_launch_attr.attr))
		pr_err("hyper_compat: sec_mm node failed\n");

	ib_class = class_create(THIS_MODULE, "input_booster");
	if (!IS_ERR(ib_class)) {
		if (class_create_file(ib_class, &class_attr_ib_mode_state))
			pr_err("hyper_compat: ib_mode_state failed\n");
		touch = device_create_with_groups(ib_class, NULL, 0, NULL,
						  ib_touch_groups, "touch");
		if (IS_ERR(touch))
			pr_err("hyper_compat: input_booster/touch failed\n");
	}
	if (input_register_handler(&ib_handler))
		pr_err("hyper_compat: input handler failed\n");

	if (!register_sysctl("vm", hc_vm_table))
		pr_err("hyper_compat: kswapd_perftune_cpumask failed\n");

	pe = proc_mkdir("perfmgr/boost_ctrl/eas_ctrl", NULL);
	if (!pe || !proc_create("perfserv_ta_uclamp_min", 0664, pe,
				&ta_uclamp_fops))
		pr_err("hyper_compat: perfserv_ta_uclamp_min failed\n");

	pr_info("hyper_compat: nodes ready\n");
	return 0;
}
late_initcall(hyper_compat_init);
