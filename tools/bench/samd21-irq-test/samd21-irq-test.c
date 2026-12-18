// SPDX-License-Identifier: GPL-2.0
/*
 * samd21-irq-test — consume the SAMD21 bridge's per-line IRQs through the
 * standard Linux GPIO interrupt interface.
 *
 * This is a bench module, not part of the product image. It requests the
 * gpiochip lines by global number, converts each to its irq with
 * gpio_to_irq(), selects an edge with irq_set_irq_type() and installs a
 * normal request_irq() handler. If the driver's irq_domain/irq_chip work,
 * toggling a module input fires exactly that line's handler and the module
 * reports which source fired through the aggregate PH6 line.
 *
 * Parameters:
 *   base  - global base of the "samd21-bridge" gpiochip (required)
 *   lines - bitmask of lines to request (default 0xff)
 *   edge  - 0 rising, 1 falling, 2 both (default 2)
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/atomic.h>

struct irq_line {
	int line;
	atomic_t count;
};

static int base = 512;   /* gpiochip base on the current image */
static int lines = 0xff;
static int edge = 2;
static struct irq_line ctx[8];
static int irqs[8];
static int requested[8];

module_param(base, int, 0444);
MODULE_PARM_DESC(base, "global base of the samd21-bridge gpiochip");
module_param(lines, int, 0444);
MODULE_PARM_DESC(lines, "bitmask of lines to request (default 0xff)");
module_param(edge, int, 0444);
MODULE_PARM_DESC(edge, "0 rising, 1 falling, 2 both (default 2)");

static irqreturn_t samd21_test_irq(int irq, void *dev_id)
{
	struct irq_line *l = dev_id;

	atomic_inc(&l->count);
	return IRQ_HANDLED;
}

static int irq_type_from_param(void)
{
	switch (edge) {
	case 0:
		return IRQ_TYPE_EDGE_RISING;
	case 1:
		return IRQ_TYPE_EDGE_FALLING;
	default:
		return IRQ_TYPE_EDGE_BOTH;
	}
}

static int __init samd21_test_init(void)
{
	unsigned int type = irq_type_from_param();
	unsigned int i;
	int ret;

	if (base < 0) {
		pr_err("samd21-irq-test: negative gpiochip base\n");
		return -EINVAL;
	}

	for (i = 0; i < 8; i++) {
		int gpio = base + i;
		int irq;

		if (!(lines & BIT(i)))
			continue;

		ctx[i].line = i;
		atomic_set(&ctx[i].count, 0);

		ret = gpio_request(gpio, "samd21-irq-test");
		if (ret) {
			pr_err("samd21-irq-test: gpio_request(%d) failed: %d\n",
			       gpio, ret);
			goto err;
		}

		ret = gpio_direction_input(gpio);
		if (ret) {
			pr_err("samd21-irq-test: direction_input(%d) failed: %d\n",
			       gpio, ret);
			gpio_free(gpio);
			goto err;
		}

		irq = gpio_to_irq(gpio);
		if (irq < 0) {
			pr_err("samd21-irq-test: gpio_to_irq(%d) failed: %d\n",
			       gpio, irq);
			gpio_free(gpio);
			ret = irq;
			goto err;
		}

		ret = irq_set_irq_type(irq, type);
		if (ret) {
			pr_err("samd21-irq-test: irq_set_type(%d, %u) failed: %d\n",
			       irq, type, ret);
			gpio_free(gpio);
			goto err;
		}

		/* Threaded handler: this is an I2C-expander style irqchip whose
		 * parent already runs in process context. request_irq() (hard
		 * handler) triggers the kernel's "enabled interrupts" warning
		 * when dispatched from the parent thread. */
		ret = request_threaded_irq(irq, NULL, samd21_test_irq,
					   IRQF_ONESHOT, "samd21-irq-test",
					   &ctx[i]);
		if (ret) {
			pr_err("samd21-irq-test: request_irq(%d) failed: %d\n",
			       irq, ret);
			gpio_free(gpio);
			goto err;
		}

		irqs[i] = irq;
		requested[i] = 1;
		pr_info("samd21-irq-test: line %u gpio %d irq %d type 0x%x\n",
			i, gpio, irq, type);
	}

	pr_info("samd21-irq-test: armed lines 0x%02x\n", lines);
	return 0;

err:
	for (i = 0; i < 8; i++) {
		if (requested[i]) {
			free_irq(irqs[i], &ctx[i]);
			gpio_free(base + i);
		}
	}
	return ret;
}

static void __exit samd21_test_exit(void)
{
	unsigned int i;

	for (i = 0; i < 8; i++) {
		if (!requested[i])
			continue;
		pr_info("samd21-irq-test: line %u count %d\n", i,
			atomic_read(&ctx[i].count));
		free_irq(irqs[i], &ctx[i]);
		gpio_free(base + i);
	}
	pr_info("samd21-irq-test: released\n");
}

module_init(samd21_test_init);
module_exit(samd21_test_exit);

MODULE_AUTHOR("reGoggles");
MODULE_DESCRIPTION("SAMD21 bridge per-line IRQ bench consumer");
MODULE_LICENSE("GPL v2");
