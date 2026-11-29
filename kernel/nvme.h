/*
 * nvme.h - NVMe（PCIe SSD）块设备驱动（真机点亮 A2）
 *
 * 与 AHCI 同模式：这是 ATA/AHCI/USB-MSC 之外的第四条块设备通路。
 *   drive 编号：ATA 0-3（PIO）、AHCI 4-11、USB MSC 12-15、**NVMe 16-19**。
 *   ata.c 的 present/read/write 在 drive >= NVME_DRIVE_BASE 时转发到这里，
 *   FS 层（exFAT/FAT/ext4/...）完全无感。
 *
 * 为什么需要它：现代笔记本的内置盘基本都是 NVMe，AHCI/SATA 通路看不到它。
 *
 * BAR0 在 4 GiB 以上时复用临时 PAE 窗口。低位 BAR 不要求 PAE。
 *
 * 缓冲：队列/Identify/数据全部静态落在 .bss（19MB 区，identity 映射
 *   == 物理地址），NVMe 直接拿内核地址当物理地址用，无需 bounce。
 *   队列基址必须按内存页（4KB）对齐，故一律 aligned(4096)。
 *
 * 简化（教学 OS，够用即止）：
 *   - 支持无元数据的 512B 和 4096B 原生逻辑块；
 *   - 单条命令最多传一页，PRP1 单页即可，**永不走 PRP List**；
 *   - 轮询完成队列，不接中断、不接 MSI-X（与 AHCI/网络栈一致）；
 *   - 只初始化第一个控制器，其余打日志跳过。
 */
#ifndef NVME_H
#define NVME_H

#include "types.h"
#include "usbmsc.h"

/* NVMe namespace 在块设备层里的 drive 编号起点：drive = NVME_DRIVE_BASE + ns */
#define NVME_DRIVE_BASE 16

/* 最多认领这么多个 namespace */
#define NVME_MAX_NS 4

/* 编译期一致性断言：NVMe 区间必须正好接在 USB MSC 区间之后。
 * 改了 USBMSC_MAX_DEV 而忘改这里（或反之）立刻编译失败，防漏改。 */
_Static_assert(NVME_DRIVE_BASE == USBMSC_DRIVE_BASE + USBMSC_MAX_DEV,
               "NVME_DRIVE_BASE must follow the USB MSC drive range");

/* 控制器探测与初始化。找不到控制器（PCI class 0x0108）时打一行日志并返回 0；
 * 找到且初始化成功返回 1；找到但初始化失败返回 -1（绝不破坏其它块设备）。 */
int nvme_init(void);

/* 已认领的 namespace 数 */
int nvme_ns_count(void);

/* ns 是否在线（越界返回 0） */
int nvme_ns_present(uint8_t ns);

/* 容量以 512B 单位暴露；原生设备 LBA 大小单独查询。 */
uint32_t nvme_ns_sectors(uint8_t ns);
uint32_t nvme_ns_lba_size(uint8_t ns);

/* Block-layer lock must cover the whole transfer (including 4Kn RMW).
 * lba/count are in 512B units. Return 0 on success, -1 on failure. */
int nvme_read_sectors(uint8_t ns, uint32_t lba, uint32_t count, uint8_t *buffer);
int nvme_write_sectors(uint8_t ns, uint32_t lba, uint32_t count, const uint8_t *buffer);
int nvme_flush(uint8_t ns);

#endif
