/*
 * snd-dbmdx.c -- ASoC Machine Driver for DBMDX
 *
 * Copyright (C) 2014 DSP Group
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

static int dbmdx_snd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct snd_soc_dai_link *link;
	struct snd_soc_card *card;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;
	link = devm_kzalloc(dev, sizeof(*link), GFP_KERNEL);
	if (!link)
		return -ENOMEM;

	link->name = "DBMDX";
	link->stream_name = "Voice capture";
	link->cpu_dai_name = "snd-soc-dummy-dai";
	link->codec_dai_name = "DBMDX_codec_dai";
	link->codec_of_node = of_parse_phandle(dev->of_node, "audio-codec", 0);
	link->platform_of_node = of_parse_phandle(dev->of_node, "audio-platform", 0);
	if (!link->codec_of_node || !link->platform_of_node) {
		ret = -EINVAL;
		goto put_nodes;
	}

	card->dev = dev;
	card->owner = THIS_MODULE;
	card->name = "dspg-dbmdx";
	card->dai_link = link;
	card->num_links = 1;

	ret = snd_soc_register_card(card);
	if (!ret)
		return 0;

put_nodes:
	of_node_put(link->codec_of_node);
	of_node_put(link->platform_of_node);
	return ret;
}

static int dbmdx_snd_remove(struct platform_device *pdev)
{
	struct snd_soc_card *card = platform_get_drvdata(pdev);

	snd_soc_unregister_card(card);
	of_node_put(card->dai_link->codec_of_node);
	of_node_put(card->dai_link->platform_of_node);
	return 0;
}

static const struct of_device_id snd_dbmdx_of_ids[] = {
	{ .compatible = "dspg,snd-dbmdx-mach-drv" },
	{ },
};
MODULE_DEVICE_TABLE(of, snd_dbmdx_of_ids);

static struct platform_driver board_dbmdx_snd_drv = {
	.driver = {
		.name = "snd-dbmdx-mach-drv",
		.of_match_table = snd_dbmdx_of_ids,
		.pm = &snd_soc_pm_ops,
	},
	.probe = dbmdx_snd_probe,
	.remove = dbmdx_snd_remove,
};
module_platform_driver(board_dbmdx_snd_drv);

MODULE_DESCRIPTION("DSP Group DBMDX voice capture card");
MODULE_LICENSE("GPL");
