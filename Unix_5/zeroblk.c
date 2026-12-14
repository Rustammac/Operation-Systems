// SPDX-License-Identifier: GPL-2.0
/*
 * zeroblk - блочное устройство, имитирующее /dev/zero.
 *
 * Устройство обслуживает только чтение: любой запрос на чтение
 * заполняет предоставленный буфер нулями. Запись запрещена
 * (диск помечен read-only, а запросы на запись завершаются ошибкой).
 *
 * Режим работы: синхронный. Запрос полностью обрабатывается и
 * завершается прямо внутри callback'а queue_rq, без отложенной работы.
 *
 * Поддерживаемые ядра: 6.0+ (проверено по API для 6.8 и 6.9+).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/highmem.h>
#include <linux/atomic.h>
#include <linux/version.h>

#define ZB_NAME        "zeroblk"
#define ZB_SECTOR_SIZE 512

/* Размер "диска" в мегабайтах (задаётся при insmod: size_mb=...) */
static unsigned long size_mb = 1024;
module_param(size_mb, ulong, 0444);
MODULE_PARM_DESC(size_mb, "Device capacity in MiB (default 1024)");

struct zeroblk_dev {
	int major;
	struct blk_mq_tag_set tag_set;
	struct gendisk *disk;

	/* Статистика для наглядности (выводится при выгрузке) */
	atomic64_t reads;        /* обработано запросов чтения   */
	atomic64_t bytes_zeroed; /* сколько байт заполнено нулями */
	atomic64_t rejected;     /* отклонённых запросов (запись и пр.) */
};

static struct zeroblk_dev zb;

/*
 * Заполняет нулями все сегменты запроса.
 * Запрос (request) состоит из одного или нескольких bio, каждый bio -
 * из сегментов bio_vec (страница + смещение + длина).
 * rq_for_each_segment обходит все сегменты всех bio запроса.
 */
static unsigned int zeroblk_fill_zeros(struct request *rq)
{
	struct req_iterator iter;
	struct bio_vec bvec;
	unsigned int total = 0;

	rq_for_each_segment(bvec, rq, iter) {
		/* memzero_page сам делает kmap/kunmap для highmem-страниц */
		memzero_page(bvec.bv_page, bvec.bv_offset, bvec.bv_len);
		total += bvec.bv_len;
	}
	return total;
}

/*
 * Главный обработчик: блочный слой вызывает его для каждого запроса.
 * Синхронный режим - запрос завершается (blk_mq_end_request) здесь же.
 */
static blk_status_t zeroblk_queue_rq(struct blk_mq_hw_ctx *hctx,
				     const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	blk_status_t status = BLK_STS_OK;

	blk_mq_start_request(rq);

	switch (req_op(rq)) {
	case REQ_OP_READ:
		atomic64_add(zeroblk_fill_zeros(rq), &zb.bytes_zeroed);
		atomic64_inc(&zb.reads);
		break;
	default:
		/* Запись, discard, flush и прочее - не поддерживаем */
		atomic64_inc(&zb.rejected);
		pr_debug(ZB_NAME ": rejected op %d at sector %llu\n",
			 req_op(rq), (unsigned long long)blk_rq_pos(rq));
		status = BLK_STS_IOERR;
		break;
	}

	blk_mq_end_request(rq, status);
	return BLK_STS_OK; /* сам запрос принят очередью успешно */
}

static const struct blk_mq_ops zeroblk_mq_ops = {
	.queue_rq = zeroblk_queue_rq,
};

static const struct block_device_operations zeroblk_fops = {
	.owner = THIS_MODULE,
};

static int __init zeroblk_init(void)
{
	int ret;

	if (size_mb == 0) {
		pr_err(ZB_NAME ": size_mb must be > 0\n");
		return -EINVAL;
	}

	atomic64_set(&zb.reads, 0);
	atomic64_set(&zb.bytes_zeroed, 0);
	atomic64_set(&zb.rejected, 0);

	/* 1. Получаем старший (major) номер устройства */
	zb.major = register_blkdev(0, ZB_NAME);
	if (zb.major < 0) {
		pr_err(ZB_NAME ": register_blkdev failed: %d\n", zb.major);
		return zb.major;
	}

	/* 2. Набор тегов blk-mq: одна аппаратная очередь */
	memset(&zb.tag_set, 0, sizeof(zb.tag_set));
	zb.tag_set.ops = &zeroblk_mq_ops;
	zb.tag_set.nr_hw_queues = 1;
	zb.tag_set.queue_depth = 128;
	zb.tag_set.numa_node = NUMA_NO_NODE;
	zb.tag_set.cmd_size = 0;
	zb.tag_set.flags = 0;

	ret = blk_mq_alloc_tag_set(&zb.tag_set);
	if (ret) {
		pr_err(ZB_NAME ": blk_mq_alloc_tag_set failed: %d\n", ret);
		goto err_unregister;
	}

	/* 3. Создаём диск вместе с очередью запросов */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
	{
		struct queue_limits lim = {
			.logical_block_size = ZB_SECTOR_SIZE,
		};
		zb.disk = blk_mq_alloc_disk(&zb.tag_set, &lim, NULL);
	}
#else
	zb.disk = blk_mq_alloc_disk(&zb.tag_set, NULL);
#endif
	if (IS_ERR(zb.disk)) {
		ret = PTR_ERR(zb.disk);
		pr_err(ZB_NAME ": blk_mq_alloc_disk failed: %d\n", ret);
		goto err_free_tags;
	}
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 9, 0)
	blk_queue_logical_block_size(zb.disk->queue, ZB_SECTOR_SIZE);
#endif

	/* 4. Параметры диска */
	zb.disk->major = zb.major;
	zb.disk->first_minor = 0;
	zb.disk->minors = 1;
	zb.disk->fops = &zeroblk_fops;
	zb.disk->private_data = &zb;
	snprintf(zb.disk->disk_name, DISK_NAME_LEN, ZB_NAME);

	/* Ёмкость задаётся в 512-байтных секторах */
	set_capacity(zb.disk, (sector_t)size_mb * 1024 * 1024 / ZB_SECTOR_SIZE);
	set_disk_ro(zb.disk, true);

	/* 5. Регистрируем диск - после этого появляется /dev/zeroblk */
	ret = add_disk(zb.disk);
	if (ret) {
		pr_err(ZB_NAME ": add_disk failed: %d\n", ret);
		goto err_put_disk;
	}

	pr_info(ZB_NAME ": loaded, major=%d, size=%lu MiB, read-only, sync mode\n",
		zb.major, size_mb);
	return 0;

err_put_disk:
	put_disk(zb.disk);
err_free_tags:
	blk_mq_free_tag_set(&zb.tag_set);
err_unregister:
	unregister_blkdev(zb.major, ZB_NAME);
	return ret;
}

static void __exit zeroblk_exit(void)
{
	/* Освобождаем ресурсы в порядке, обратном созданию */
	del_gendisk(zb.disk);
	put_disk(zb.disk);
	blk_mq_free_tag_set(&zb.tag_set);
	unregister_blkdev(zb.major, ZB_NAME);

	pr_info(ZB_NAME ": unloaded. read requests=%lld, bytes zeroed=%lld, rejected=%lld\n",
		(long long)atomic64_read(&zb.reads),
		(long long)atomic64_read(&zb.bytes_zeroed),
		(long long)atomic64_read(&zb.rejected));
}

module_init(zeroblk_init);
module_exit(zeroblk_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Unix lab 5");
MODULE_DESCRIPTION("Read-only block device that returns zeros (like /dev/zero)");
