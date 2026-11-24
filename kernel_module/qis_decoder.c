// SPDX-License-Identifier: GPL-2.0
/*
 * qis_decoder.c — In-kernel QIS v2.1 decoder (/proc/qis_rx + /proc/qis_info)
 *
 * Directly consumes QIS binary streams produced by the QSL compiler
 * (qsl_compiler_v2.py, ISA v2.1: 4-byte fixed-length families, EWOP 8B).
 * Family encoding is aligned with qis_pkg.vh SSOT (hi-nibble families):
 *   0x0 QOP | 0x1 WOP | 0x2 MOP(+EWOP) | 0x3 TOP | 0x4 POP | 0x5 EMQ
 *   0x6 BRH | 0x7 LSU | 0xF SYS
 * Verified in QEMU with the Kuramoto kernel: compile .qs → QIS2 in initramfs,
 * stream bytes into /proc/qis_rx, decode statistics via /proc/qis_info.
 *
 * SYS subclass 8/9 carry Kuramoto scheduler parameters (K, dt_us) — decoded
 * and reported to the kernel log as a direct QIS→kernel parameter channel.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define QIS_MAGIC0 'Q'
#define QIS_MAGIC1 'I'
#define QIS_MAGIC2 'S'
#define QIS_MAGIC3 '2'

#define QIS_NAMES_MAX 8

struct qis_decoder_stat {
	spinlock_t lock;
	unsigned long total;		/* decoded instructions */
	unsigned long fam[16];		/* per-family counts */
	unsigned long unknown;
	unsigned long bytes;		/* stream bytes consumed */
	unsigned long kuramoto_k;	/* last QIS SYS.sub8 value (coupling K) */
	unsigned long kuramoto_dt;	/* last QIS SYS.sub9 value (dt in us) */
	unsigned long streams;	/* QIS streams received */
	unsigned long ewop;		/* EWOP count */
	/* ring of last decoded names */
	char last_name[QIS_NAMES_MAX][24];
	unsigned int last_pc[QIS_NAMES_MAX];
	unsigned int last_idx;
};

static struct qis_decoder_stat g_qis;

static void qis_note(struct qis_decoder_stat *st, const char *name)
{
	int i = st->last_idx;
	strscpy(st->last_name[i], name, sizeof(st->last_name[i]));
	st->last_pc[i] = (unsigned int)st->total;
	st->last_idx = (i + 1) % QIS_NAMES_MAX;
}

/* Decode one instruction at buf+off, return consumed bytes (0 = stop/error) */
static unsigned int qis_decode_one(const u8 *buf, unsigned int len,
				   unsigned int off,
				   struct qis_decoder_stat *st)
{
	u8 b0, b1, b2, b3, b4, b5, b6, b7;
	unsigned int fh, sub;
	char name[24];

	if (off + 4 > len)
		return 0;
	b0 = buf[off]; b1 = buf[off + 1]; b2 = buf[off + 2]; b3 = buf[off + 3];
	fh = b0 >> 4;
	if (fh > 0x7 && fh != 0xF) {
		st->unknown++;
		st->fam[15]++;
		return 4;
	}
	st->fam[fh]++;
	switch (fh) {
	case 0x0: /* QOP: sub=hi2, quant, poff; dim = b1:b2 */
		sub = (b0 >> 4) & 3;
		snprintf(name, sizeof(name), "QOP.%d q%d p%d dim=%u",
			 sub, (b0 >> 2) & 3, b0 & 3, (b1 << 8) | b2);
		break;
	case 0x1: /* WOP */
		sub = (b0 >> 2) & 3;
		snprintf(name, sizeof(name), "WOP.%d head=%u t=%u p=%u",
			 sub, b0 & 3, b1 >> 4, b1 & 0xF);
		break;
	case 0x2: /* MOP / EWOP */
		sub = (b0 >> 1) & 7;
		if (sub == 7) {
			if (off + 8 > len)
				return 0;
			b4 = buf[off + 4]; b5 = buf[off + 5];
			b6 = buf[off + 6]; b7 = buf[off + 7];
			st->ewop++;
			snprintf(name, sizeof(name),
				 "EWOP op=%u r%u,r%u->r%u dim=%u",
				 b5, ((b0 & 1) << 5) | (b1 >> 3), b4, b1 & 7,
				 (b6 << 8) | b7);
			st->fam[2]++;
			st->total++;
			qis_note(st, name);
			return 8;
		}
		snprintf(name, sizeof(name),
			 "MOP.%d r%u->r%u x=%u",
			 sub, ((b0 & 1) << 5) | (b1 >> 3), b1 & 7,
			 (b2 << 8) | b3);
		break;
	case 0x3: /* TOP */
		sub = (b0 >> 2) & 3;
		if (sub == 1)
			snprintf(name, sizeof(name), "TTM @%u dim=%u",
				 b1, (b2 << 8) | b3);
		else if (sub == 2)
			snprintf(name, sizeof(name), "TTQ q=%u", b1);
		else
			snprintf(name, sizeof(name), "TTC dir=%u qb=%u",
				 (b1 >> 3) & 1, b1 & 7);
		break;
	case 0x4: /* POP */
		sub = (b0 >> 2) & 3;
		snprintf(name, sizeof(name), "POP.%d e=%u", sub, b0 & 3);
		break;
	case 0x5: /* EMQ */
		sub = (b0 >> 2) & 3;
		snprintf(name, sizeof(name), "EMQ.%d e=%u", sub, b0 & 3);
		break;
	case 0x6: /* BRH */
		sub = (b0 >> 2) & 3;
		snprintf(name, sizeof(name),
			 "BRH.%d r%u,r%u rd%u imm=%d",
			 sub, b1 & 0xF, b2 >> 4, b1 >> 4,
			 (s16)(((b2 & 0xF) << 8) | b3));
		break;
	case 0x7: /* LSU */
		sub = (b0 >> 2) & 3;
		snprintf(name, sizeof(name),
			 "LSU.%d r%u=[r%u+%d]",
			 sub, b1 >> 4, b1 & 0xF,
			 (s16)(((b2 & 0xF) << 8) | b3));
		break;
	case 0xF: /* SYS — 0x8: K, 0x9: dt_us (Kuramoto param channel) */
		sub = b0 & 0xF;
		if (sub == 8) {
			st->kuramoto_k = (b1 << 8) | b2;
			snprintf(name, sizeof(name), "SYS.K=%lu", st->kuramoto_k);
			pr_info("qis_decoder: Kuramoto coupling K <- %lu (QIS SYS.8)\n",
				st->kuramoto_k);
		} else if (sub == 9) {
			st->kuramoto_dt = (b1 << 8) | b2;
			snprintf(name, sizeof(name), "SYS.dt=%luus",
				 st->kuramoto_dt);
			pr_info("qis_decoder: Kuramoto dt <- %lu us (QIS SYS.9)\n",
				st->kuramoto_dt);
		} else if (sub == 1) {
			snprintf(name, sizeof(name), "SYS.NOP");
		} else if (sub == 0) {
			snprintf(name, sizeof(name), "SYS.BARRIER");
		} else if (sub == 0xF) {
			snprintf(name, sizeof(name), "SYS.HLT");
		} else {
			snprintf(name, sizeof(name), "SYS.%u", sub);
		}
		break;
	default:
		snprintf(name, sizeof(name), "UNK_%X", fh);
		break;
	}
	st->total++;
	st->bytes += 4;
	qis_note(st, name);
	return 4;
}

static ssize_t qis_rx_write(struct file *file, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	u8 *buf;
	unsigned int off = 0, consumed;
	unsigned long flags;

	if (count == 0 || count > 65536)
		return -EINVAL;
	buf = kmalloc(count, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (copy_from_user(buf, ubuf, count)) {
		kfree(buf);
		return -EFAULT;
	}
	/* tolerate QIS2 magic prefix */
	if (count >= 4 && buf[0] == QIS_MAGIC0 && buf[1] == QIS_MAGIC1 &&
	    buf[2] == QIS_MAGIC2 && buf[3] == QIS_MAGIC3)
		off = 4;

	spin_lock_irqsave(&g_qis.lock, flags);
	while (off < count) {
		consumed = qis_decode_one(buf, count, off, &g_qis);
		if (!consumed)
			break;
		off += consumed;
	}
	g_qis.bytes += off;
	g_qis.streams++;
	spin_unlock_irqrestore(&g_qis.lock, flags);

	/* per-stream printk removed: it dominated decode throughput in QEMU;
	 * aggregate stats are read via /proc/qis_info (SYS.8/9 keep their logs) */
	kfree(buf);
	return count;
}

static int qis_info_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	int i;
	unsigned long total, unknown, ewop, k, dt;

	spin_lock_irqsave(&g_qis.lock, flags);
	total = g_qis.total; unknown = g_qis.unknown; ewop = g_qis.ewop;
	k = g_qis.kuramoto_k; dt = g_qis.kuramoto_dt;
	seq_printf(m, "QIS v2.1 in-kernel decoder (QSL compiler output)\n");
	seq_printf(m, "instructions:  %lu (streams %lu)\n", total, g_qis.streams);
	seq_printf(m, "unknown:       %lu\n", unknown);
	seq_printf(m, "ewop (8B):     %lu\n", ewop);
	seq_printf(m, "kuramoto K:    %lu\n", k);
	seq_printf(m, "kuramoto dt:   %lu us\n", dt);
	seq_puts(m, "families:\n");
	seq_printf(m, "  QOP %lu  WOP %lu  MOP %lu  TOP %lu\n",
		   g_qis.fam[0x0], g_qis.fam[0x1], g_qis.fam[0x2], g_qis.fam[0x3]);
	seq_printf(m, "  POP %lu  EMQ %lu  BRH %lu  LSU %lu  SYS %lu\n",
		   g_qis.fam[0x4], g_qis.fam[0x5], g_qis.fam[0x6],
		   g_qis.fam[0x7], g_qis.fam[0xF]);
	seq_puts(m, "last instructions:\n");
	for (i = 0; i < QIS_NAMES_MAX; i++) {
		int idx = (g_qis.last_idx + i) % QIS_NAMES_MAX;
		if (g_qis.last_name[idx][0])
			seq_printf(m, "  #%u %s\n", g_qis.last_pc[idx],
				   g_qis.last_name[idx]);
	}
	spin_unlock_irqrestore(&g_qis.lock, flags);
	return 0;
}

static int qis_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, qis_info_show, NULL);
}

static const struct proc_ops qis_info_ops = {
	.proc_open = qis_info_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops qis_rx_ops = {
	.proc_write = qis_rx_write,
};

static int __init qis_decoder_init(void)
{
	spin_lock_init(&g_qis.lock);
	proc_create("qis_rx", 0200, NULL, &qis_rx_ops);
	proc_create("qis_info", 0444, NULL, &qis_info_ops);
	pr_info("qis_decoder: QIS v2.1 in-kernel decoder ready "
		"(/proc/qis_rx <- QSL compiler output, /proc/qis_info)\n");
	return 0;
}

static void __exit qis_decoder_exit(void)
{
	remove_proc_entry("qis_rx", NULL);
	remove_proc_entry("qis_info", NULL);
	pr_info("qis_decoder: unloaded\n");
}

module_init(qis_decoder_init);
module_exit(qis_decoder_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QIS v2.1 in-kernel decoder for QSL compiler output");
