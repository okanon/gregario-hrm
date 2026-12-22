/*
 * Log line format: the standard Zephyr text format, with the module name
 * right-aligned to a fixed width so that the messages line up:
 *
 *   [00:00:01.180,053] <inf>      relay: downstream connected ...
 *   [00:00:01.180,114] <inf> downstream: advertising (fast)
 *
 * Same steps as log_output_msg_process() in Zephyr 4.4.2
 * (subsys/logging/log_output.c); only the source name is padded. Longer
 * names (some Zephyr modules) are printed in full.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_msg.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_output_custom.h>
#include <zephyr/sys/printk.h>
#include <string.h>

static void aligned_msg_process(const struct log_output *output, struct log_msg *msg,
				uint32_t flags)
{
	log_timestamp_t timestamp = log_msg_get_timestamp(msg);
	uint8_t level = log_msg_get_level(msg);
	uint8_t domain_id = log_msg_get_domain(msg);
	int16_t source_id = log_msg_get_source_id(msg);
	const char *dname = IS_ENABLED(CONFIG_LOG_DOMAIN_NAME_PREFIX) ?
		log_domain_name_get(domain_id) : NULL;
	const char *sname = source_id >= 0 ? log_source_name_get(domain_id, source_id) : NULL;
	char padded[CONFIG_APP_LOG_SOURCE_WIDTH + 1];
	size_t plen, dlen;
	uint8_t *package = log_msg_get_package(msg, &plen);
	uint8_t *data = log_msg_get_data(msg, &dlen);

	if (sname != NULL && strlen(sname) < CONFIG_APP_LOG_SOURCE_WIDTH) {
		snprintk(padded, sizeof(padded), "%*s", CONFIG_APP_LOG_SOURCE_WIDTH, sname);
		sname = padded;
	}

	log_output_process(output, timestamp, dname, sname, (k_tid_t)log_msg_get_tid(msg),
			   log_msg_get_core_id(msg), level, plen > 0 ? package : NULL, data, dlen,
			   flags);
}

/* Set before any message is processed: without a formatter the custom
 * output prints nothing, including on a fatal error (panic mode). */
static int log_format_init(void)
{
	log_custom_output_msg_set(aligned_msg_process);
	return 0;
}

SYS_INIT(log_format_init, PRE_KERNEL_1, 0);
