// SPDX-License-Identifier: GPL-2.0-only
/*
 * Experimental PM8350B RichTap RTP transport for Marble.
 * ABI numbers referenced from Motorola SM8475 GPL driver (5d401cba0e95).
 * Reuse the local Qualcomm FIFO and voltage handling, not donor playback
 * or user-mapped kernel pointers. Experimental buffered stream support is
 * deliberately bounded; it does not guarantee continuous hardware output.
 */
#define RT_IOCTL_GROUP 0x52
#define RT_GET_HWINFO _IO(RT_IOCTL_GROUP, 0x03)
#define RT_SETTING_GAIN _IO(RT_IOCTL_GROUP, 0x05)
#define RT_OFF_MODE _IO(RT_IOCTL_GROUP, 0x06)
#define RT_RTP_MODE _IO(RT_IOCTL_GROUP, 0x09)
#define RT_STREAM_MODE _IO(RT_IOCTL_GROUP, 0x0A)
#define RT_GET_F0 _IO(RT_IOCTL_GROUP, 0x11)
#define RT_STOP_MODE _IO(RT_IOCTL_GROUP, 0x12)
#define RT_PMIC_8350B 0x06
#define RT_BUFFER_SIZE 16000U
#define RT_GAIN_MAX 128U
#define RT_TEST_GAIN_CAP 64U
#define RT_RING_COUNT 16U
#define RT_SLOT_BYTES 1000U
#define RT_STATUS_VALID 0x55
#define RT_STATUS_FINISHED 0xAA
#define RT_STATUS_INVALID 0xFF
#define RT_RING_BYTES (RT_RING_COUNT * 1024U)
#define RT_STREAM_LIMIT_MS 5000U
#define RT_STREAM_IDLE_MS 500U

/* Match the donor's 64-bit wire layout, never use its pointer fields. */
struct rt_slot {
	u8 status;
	u8 bit;
	s16 length;
	u32 reserve;
	u64 reserved_kernel_next;
	u64 reserved_user_next;
	u8 data[RT_SLOT_BYTES];
};

struct rt_file {
	struct rt_slot *ring;
	bool mapped;
	bool streaming;
	bool finished;
	u32 index;
	unsigned long deadline;
	unsigned long idle_deadline;
};

/* Serialize lifetime and exclusive ownership; no user pointers are retained. */
static DEFINE_MUTEX(rt_lock);
static struct haptics_chip *rt_chip;
static struct file *rt_owner;
static void richtap_stream_worker(struct work_struct *work);
static DECLARE_DELAYED_WORK(rt_stream_work, richtap_stream_worker);

static int richtap_ff_open(struct input_dev *input)
{
	struct haptics_chip *chip = input_get_drvdata(input);

	return READ_ONCE(chip->richtap_claimed) ? -EBUSY : 0;
}

static int richtap_stop(struct haptics_chip *chip)
{
	int rc, power_rc;

	mutex_lock(&chip->play.lock);
	if (atomic_read(&chip->play.fifo_status.is_busy)) {
		atomic_set(&chip->play.fifo_status.cancelled, 1);
		rc = haptics_stop_fifo_play(chip);
	} else {
		rc = haptics_enable_play(chip, false);
	}
	mutex_unlock(&chip->play.lock);
	power_rc = haptics_enable_hpwr_vreg(chip, false);
	return rc < 0 ? rc : power_rc;
}

static void richtap_stream_cancel(struct rt_file *ctx)
{
	if (ctx)
		ctx->streaming = false;
	cancel_delayed_work(&rt_stream_work);
}

/* Existing input FF users must close before the experimental transport opens. */
static int richtap_open(struct inode *inode, struct file *file)
{
	struct haptics_chip *chip;
	struct rt_file *ctx;
	int rc = 0;

	BUILD_BUG_ON(sizeof(struct rt_slot) != 1024);
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->ring = vmalloc_user(RT_RING_BYTES);
	if (!ctx->ring) {
		kfree(ctx);
		return -ENOMEM;
	}
	mutex_lock(&rt_lock);
	chip = rt_chip;
	if (!chip) {
		rc = -ENODEV;
		goto out;
	}
	if (rt_owner) {
		rc = -EBUSY;
		goto out;
	}
	mutex_lock(&chip->input_dev->mutex);
	if (chip->input_dev->users) {
		dev_warn(chip->dev, "RichTap open blocked by %u input users\n",
			 chip->input_dev->users);
		rc = -EBUSY;
	} else {
		WRITE_ONCE(chip->richtap_claimed, true);
		chip->richtap_gain = RT_TEST_GAIN_CAP;
		file->private_data = ctx;
		rt_owner = file;
		dev_info(chip->dev, "RichTap test transport claimed\n");
	}
	mutex_unlock(&chip->input_dev->mutex);
out:
	mutex_unlock(&rt_lock);
	if (rc) {
		vfree(ctx->ring);
		kfree(ctx);
	}
	return rc;
}

static int richtap_release(struct inode *inode, struct file *file)
{
	struct rt_file *ctx = file->private_data;

	mutex_lock(&rt_lock);
	if (rt_chip && rt_owner == file) {
		richtap_stream_cancel(ctx);
		richtap_stop(rt_chip);
		mutex_lock(&rt_chip->input_dev->mutex);
		WRITE_ONCE(rt_chip->richtap_claimed, false);
		mutex_unlock(&rt_chip->input_dev->mutex);
		rt_owner = NULL;
	}
	mutex_unlock(&rt_lock);
	/* A file-backed VMA holds a file reference until it is unmapped. */
	vfree(ctx->ring);
	kfree(ctx);
	return 0;
}

/* Takes ownership of samples, including on failure. */
static int richtap_play_samples(struct haptics_chip *chip, u8 *samples, u32 len)
{
	struct haptics_play_info *play = &chip->play;
	struct fifo_cfg *fifo;
	u32 ceiling;
	int rc, period;

	if (!chip->custom_effect || !chip->custom_effect->fifo) {
		rc = -ENODEV;
		goto free_samples;
	}
	period = haptics_convert_sample_period(chip, 24000);
	if (period < 0) {
		rc = period;
		goto free_samples;
	}
	rc = richtap_stop(chip);
	if (rc < 0)
		goto free_samples;
	mutex_lock(&play->lock);
	if (play->in_calibration ||
	    atomic_read(&play->fifo_status.is_busy)) {
		rc = -EBUSY;
		goto unlock_free;
	}
	fifo = chip->custom_effect->fifo;
	kvfree(fifo->samples);
	fifo->samples = samples;
	samples = NULL;
	fifo->period_per_s = period;
	fifo->num_s = len;
	fifo->play_length_us = get_fifo_play_length_us(fifo,
				chip->custom_effect->t_lra_us);
	play->effect = chip->custom_effect;
	play->brake = NULL;
	/* Never exceed the stock Marble custom effect limit (4200 mV)
	 * or the configured device limit. Existing hardware clamps also apply. */
	ceiling = min_t(u32, 4200, chip->custom_effect->vmax_mv);
	ceiling = min(ceiling, chip->config.vmax_mv);
	play->vmax_mv = ceiling * chip->richtap_gain / RT_GAIN_MAX;
	rc = haptics_set_vmax_mv(chip, play->vmax_mv);
	if (rc < 0)
		goto cleanup_fifo;
	if (chip->wa_flags & TOGGLE_EN_TO_FLUSH_FIFO) {
		rc = haptics_toggle_module_enable(chip);
		if (rc < 0)
			goto cleanup_fifo;
	}
	rc = haptics_enable_autores(chip, !play->effect->auto_res_disable);
	if (rc < 0)
		goto cleanup_fifo;
	play->pattern_src = FIFO;
	rc = haptics_set_fifo(chip, fifo);
	if (rc < 0)
		goto cleanup_fifo;
	mutex_unlock(&play->lock);

	rc = haptics_enable_hpwr_vreg(chip, true);
	if (rc < 0)
		goto stop;
	rc = haptics_wait_hboost_ready(chip);
	if (rc < 0)
		goto stop;
	mutex_lock(&play->lock);
	rc = haptics_enable_play(chip, true);
	mutex_unlock(&play->lock);
	if (rc < 0)
		goto stop;
	goto done;

cleanup_fifo:
	if (!atomic_read(&play->fifo_status.is_busy)) {
		kvfree(fifo->samples);
		fifo->samples = NULL;
	}
	mutex_unlock(&play->lock);
stop:
	richtap_stop(chip);
	goto done;
unlock_free:
	mutex_unlock(&play->lock);
free_samples:
	kfree(samples);
done:
	return rc;
}

static int richtap_rtp(struct haptics_chip *chip, const void __user *arg)
{
	u8 *packet, *samples;
	u32 len;

	packet = memdup_user(arg, RT_BUFFER_SIZE);
	if (IS_ERR(packet))
		return PTR_ERR(packet);
	memcpy(&len, packet, sizeof(len));
	if (!len || len > RT_BUFFER_SIZE - sizeof(len)) {
		kfree(packet);
		return -EINVAL;
	}
	samples = kmemdup(packet + sizeof(len), len, GFP_KERNEL);
	kfree(packet);
	if (!samples)
		return -ENOMEM;
	return richtap_play_samples(chip, samples, len);
}

static int richtap_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct rt_file *ctx = file->private_data;
	int rc;

	if (vma->vm_pgoff || vma->vm_end - vma->vm_start != RT_RING_BYTES ||
	    !(vma->vm_flags & VM_SHARED) || !(vma->vm_flags & VM_READ) ||
	    !(vma->vm_flags & VM_WRITE) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	vma->vm_flags &= ~VM_MAYEXEC;
	vma->vm_flags |= VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY;

	mutex_lock(&rt_lock);
	if (!rt_chip || rt_owner != file) {
		rc = -ENODEV;
	} else {
		rc = remap_vmalloc_range(vma, ctx->ring, 0);
		if (!rc)
			ctx->mapped = true;
	}
	mutex_unlock(&rt_lock);
	return rc;
}

/*
 * Copy available slots into a private batch, then play using the existing
 * FIFO path. No kernel addresses are exported, no shared pointers followed.
 * Batches may have gaps: this is not yet a gapless streaming driver.
 */
static void richtap_stream_worker(struct work_struct *work)
{
	struct haptics_chip *chip;
	struct rt_file *ctx;
	struct rt_slot *slot;
	u8 *samples = NULL, status;
	u32 total = 0, i;
	s16 len;
	int rc = 0;

	mutex_lock(&rt_lock);
	chip = rt_chip;
	if (!chip || !rt_owner)
		goto out;
	ctx = rt_owner->private_data;
	if (!ctx->streaming)
		goto out;
	if (time_after_eq(jiffies, ctx->deadline)) {
		rc = -ETIMEDOUT;
		goto stop;
	}
	if (atomic_read(&chip->play.fifo_status.is_busy))
		goto reschedule;
	if (ctx->finished)
		goto stop;

	samples = kmalloc(RT_RING_COUNT * RT_SLOT_BYTES, GFP_KERNEL);
	if (!samples) {
		rc = -ENOMEM;
		goto stop;
	}
	for (i = 0; i < RT_RING_COUNT; i++) {
		slot = &ctx->ring[ctx->index];
		status = READ_ONCE(slot->status);
		if (status == RT_STATUS_FINISHED) {
			ctx->finished = true;
			break;
		}
		if (status != RT_STATUS_VALID)
			break;
		smp_rmb();
		len = READ_ONCE(slot->length);
		if (len <= 0 || len > RT_SLOT_BYTES) {
			rc = -EINVAL;
			goto stop;
		}
		memcpy(samples + total, slot->data, len);
		total += len;
		WRITE_ONCE(slot->length, 0);
		smp_wmb();
		WRITE_ONCE(slot->status, RT_STATUS_INVALID);
		ctx->index = (ctx->index + 1) % RT_RING_COUNT;
	}
	if (total) {
		rc = richtap_play_samples(chip, samples, total);
		samples = NULL;
		if (rc < 0)
			goto stop;
		ctx->idle_deadline = jiffies + msecs_to_jiffies(RT_STREAM_IDLE_MS);
	} else if (ctx->finished ||
		   time_after_eq(jiffies, ctx->idle_deadline)) {
		goto stop;
	}
reschedule:
	mod_delayed_work(system_freezable_wq, &rt_stream_work,
			 msecs_to_jiffies(4));
	goto out;
stop:
	if (rc)
		dev_warn(chip->dev, "RichTap stream stopped: %d\n", rc);
	ctx->streaming = false;
	richtap_stop(chip);
out:
	kfree(samples);
	mutex_unlock(&rt_lock);
}

static int richtap_start_stream(struct haptics_chip *chip, struct rt_file *ctx)
{
	int rc, i;

	if (!ctx->mapped)
		return -EINVAL;
	richtap_stream_cancel(ctx);
	rc = richtap_stop(chip);
	if (rc < 0)
		return rc;
	for (i = 0; i < RT_RING_COUNT; i++) {
		WRITE_ONCE(ctx->ring[i].length, 0);
		smp_wmb();
		WRITE_ONCE(ctx->ring[i].status, RT_STATUS_INVALID);
	}
	ctx->index = 0;
	ctx->finished = false;
	ctx->streaming = true;
	ctx->deadline = jiffies + msecs_to_jiffies(RT_STREAM_LIMIT_MS);
	ctx->idle_deadline = jiffies + msecs_to_jiffies(RT_STREAM_IDLE_MS);
	mod_delayed_work(system_freezable_wq, &rt_stream_work, 0);
	return 0;
}

/* Existing suspend path handles the hardware shutdown. */
static void richtap_quiesce(struct haptics_chip *chip)
{
	mutex_lock(&rt_lock);
	if (rt_chip == chip && rt_owner)
		richtap_stream_cancel(rt_owner->private_data);
	mutex_unlock(&rt_lock);
}

static long richtap_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct haptics_chip *chip;
	u32 val;
	int rc = 0;

	mutex_lock(&rt_lock);
	chip = rt_chip;
	if (!chip || rt_owner != file) {
		rc = -ENODEV;
		goto out;
	}
	switch (cmd) {
	case RT_GET_HWINFO:
		val = RT_PMIC_8350B;
		if (copy_to_user((void __user *)arg, &val, sizeof(val)))
			rc = -EFAULT;
		break;
	case RT_GET_F0:
		if (!chip->config.cl_t_lra_us) {
			rc = -ENODATA;
			break;
		}
		val = USEC_PER_SEC / chip->config.cl_t_lra_us;
		if (copy_to_user((void __user *)arg, &val, sizeof(val)))
			rc = -EFAULT;
		break;
	case RT_SETTING_GAIN:
		if (arg > RT_GAIN_MAX) {
			rc = -EINVAL;
			break;
		}
		chip->richtap_gain = min_t(u32, arg, RT_TEST_GAIN_CAP);
		break;
	case RT_RTP_MODE:
		richtap_stream_cancel(file->private_data);
		rc = richtap_rtp(chip, (void __user *)arg);
		break;
	case RT_STREAM_MODE:
		rc = richtap_start_stream(chip, file->private_data);
		break;
	case RT_OFF_MODE:
	case RT_STOP_MODE:
		richtap_stream_cancel(file->private_data);
		rc = richtap_stop(chip);
		break;
	default:
		dev_warn_ratelimited(chip->dev, "RichTap unsupported ioctl: 0x%x\n", cmd);
		rc = -ENOTTY;
		break;
	}
out:
	mutex_unlock(&rt_lock);
	return rc;
}

static const struct file_operations rt_fops = {
	.owner = THIS_MODULE,
	.open = richtap_open,
	.release = richtap_release,
	.unlocked_ioctl = richtap_ioctl,
	.mmap = richtap_mmap,
	.llseek = no_llseek,
};

static struct miscdevice rt_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qcom_haptic",
	.fops = &rt_fops,
	.mode = 0600,
};

static void richtap_register(struct haptics_chip *chip)
{
	int rc;

	if (chip->hw_type != HAP520 || chip->config.is_erm)
		return;
	mutex_lock(&rt_lock);
	if (rt_chip) {
		mutex_unlock(&rt_lock);
		return;
	}
	rt_chip = chip;
	mutex_unlock(&rt_lock);
	rc = misc_register(&rt_misc);
	if (rc) {
		mutex_lock(&rt_lock);
		rt_chip = NULL;
		mutex_unlock(&rt_lock);
		dev_warn(chip->dev, "RichTap test node registration failed: %d\n", rc);
	} else {
		dev_info(chip->dev, "RichTap test node registered\n");
	}
}

static void richtap_unregister(struct haptics_chip *chip)
{
	mutex_lock(&rt_lock);
	if (rt_chip != chip) {
		mutex_unlock(&rt_lock);
		return;
	}
	if (rt_owner) {
		richtap_stream_cancel(rt_owner->private_data);
		richtap_stop(chip);
	}
	rt_owner = NULL;
	rt_chip = NULL;
	mutex_unlock(&rt_lock);
	cancel_delayed_work_sync(&rt_stream_work);
	misc_deregister(&rt_misc);
}
