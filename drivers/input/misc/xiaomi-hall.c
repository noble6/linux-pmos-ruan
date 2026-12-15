// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lid (keyboard cover) sensor of Xiaomi tablets such as the Redmi Pad Pro.
 *
 * The audio DSP watches the hall sensor and signals the host through two
 * SMP2P interrupts, "open" and "close". The sensor output is also routed
 * to a TLMM pin, which gives the state at probe time.
 */
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

struct xiaomi_hall {
	struct input_dev *input;
	struct gpio_desc *gpio;
	int open_irq;
	int close_irq;
};

static void xiaomi_hall_report(struct xiaomi_hall *hall, bool closed)
{
	input_report_switch(hall->input, SW_LID, closed);
	input_sync(hall->input);
}

static irqreturn_t xiaomi_hall_irq(int irq, void *data)
{
	struct xiaomi_hall *hall = data;

	xiaomi_hall_report(hall, irq == hall->close_irq);
	return IRQ_HANDLED;
}

static int xiaomi_hall_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xiaomi_hall *hall;
	int ret;

	hall = devm_kzalloc(dev, sizeof(*hall), GFP_KERNEL);
	if (!hall)
		return -ENOMEM;
	platform_set_drvdata(pdev, hall);

	hall->open_irq = platform_get_irq_byname(pdev, "open");
	if (hall->open_irq < 0)
		return hall->open_irq;
	hall->close_irq = platform_get_irq_byname(pdev, "close");
	if (hall->close_irq < 0)
		return hall->close_irq;

	hall->gpio = devm_gpiod_get_optional(dev, NULL, GPIOD_IN);
	if (IS_ERR(hall->gpio))
		return dev_err_probe(dev, PTR_ERR(hall->gpio),
				     "failed to get the sensor gpio\n");

	hall->input = devm_input_allocate_device(dev);
	if (!hall->input)
		return -ENOMEM;
	hall->input->name = "Lid Switch";
	hall->input->phys = "xiaomi-hall/input0";
	hall->input->id.bustype = BUS_HOST;
	input_set_capability(hall->input, EV_SW, SW_LID);

	ret = input_register_device(hall->input);
	if (ret)
		return ret;

	if (hall->gpio)
		xiaomi_hall_report(hall, gpiod_get_value_cansleep(hall->gpio) > 0);

	ret = devm_request_threaded_irq(dev, hall->open_irq, NULL,
					xiaomi_hall_irq, IRQF_ONESHOT,
					"hall-open", hall);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, hall->close_irq, NULL,
					xiaomi_hall_irq, IRQF_ONESHOT,
					"hall-close", hall);
	if (ret)
		return ret;

	device_init_wakeup(dev, true);
	return 0;
}

static int xiaomi_hall_suspend(struct device *dev)
{
	struct xiaomi_hall *hall = dev_get_drvdata(dev);

	if (device_may_wakeup(dev)) {
		enable_irq_wake(hall->open_irq);
		enable_irq_wake(hall->close_irq);
	}
	return 0;
}

static int xiaomi_hall_resume(struct device *dev)
{
	struct xiaomi_hall *hall = dev_get_drvdata(dev);

	if (device_may_wakeup(dev)) {
		disable_irq_wake(hall->open_irq);
		disable_irq_wake(hall->close_irq);
	}
	if (hall->gpio)
		xiaomi_hall_report(hall, gpiod_get_value_cansleep(hall->gpio) > 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(xiaomi_hall_pm, xiaomi_hall_suspend,
				xiaomi_hall_resume);

static const struct of_device_id xiaomi_hall_of_match[] = {
	{ .compatible = "xiaomi,hall-lid" },
	{ }
};
MODULE_DEVICE_TABLE(of, xiaomi_hall_of_match);

static struct platform_driver xiaomi_hall_driver = {
	.probe = xiaomi_hall_probe,
	.driver = {
		.name = "xiaomi-hall",
		.of_match_table = xiaomi_hall_of_match,
		.pm = pm_sleep_ptr(&xiaomi_hall_pm),
	},
};
module_platform_driver(xiaomi_hall_driver);

MODULE_DESCRIPTION("Xiaomi tablet lid sensor");
MODULE_LICENSE("GPL");
