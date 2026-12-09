// SPDX-License-Identifier: GPL-2.0-only
/*
 * Experimental PM8350B RichTap RTP transport for Marble.
 * ABI numbers referenced from Motorola SM8475 GPL driver (5d401cba0e95).
 * Reuse the local Qualcomm FIFO and voltage handling, not donor playback
 * or user-mapped kernel pointers. No streaming ABI is advertised.
 */
#define RT_IOCTL_GROUP 0x52
#define RT_GET_HWINFO _IO(RT_IOCTL_GROUP, 0x03)
#define RT_SETTING_GAIN _IO(RT_IOCTL_GROUP, 0x05)
#define RT_OFF_MODE _IO(RT_IOCTL_GROUP, 0x06)
#define RT_RTP_MODE _IO(RT_IOCTL_GROUP, 0x09)
#define RT_GET_F0 _IO(RT_IOCTL_GROUP, 0x11)
#define RT_STOP_MODE _IO(RT_IOCTL_GROUP, 0x12)
#define RT_PMIC_8350B 0x06
#define RT_BUFFER_SIZE 16000U
#define RT_GAIN_MAX 128U

/* Serialize lifetime and exclusive ownership; no user pointers are retained. */
static DEFINE_MUTEX(rt_lock);
static struct haptics_chip *rt_chip;
static struct file *rt_owner;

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

/* Existing input FF users must close before the experimental transport opens. */
static int richtap_open(struct inode *inode, struct file *file)
{
	struct haptics_chip *chip;
	int rc = 0;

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
		rc = -EBUSY;
	} else {
		WRITE_ONCE(chip->richtap_claimed, true);
		chip->richtap_gain = RT_GAIN_MAX;
		rt_owner = file;
	}
	mutex_unlock(&chip->input_dev->mutex);
out:
	mutex_unlock(&rt_lock);
	return rc;
}

static int richtap_release(struct inode *inode, struct file *file)
{
	mutex_lock(&rt_lock);
	if (rt_chip && rt_owner == file) {
		richtap_stop(rt_chip);
		mutex_lock(&rt_chip->input_dev->mutex);
		WRITE_ONCE(rt_chip->richtap_claimed, false);
		mutex_unlock(&rt_chip->input_dev->mutex);
		rt_owner = NULL;
	}
	mutex_unlock(&rt_lock);
	return 0;
}

static int richtap_rtp(struct haptics_chip *chip, const void __user *arg)
{
	struct haptics_play_info *play = &chip->play;
	struct fifo_cfg *fifo;
	u8 *packet, *samples;
	u32 len, ceiling;
	int rc, period;

	/* Snapshot the entire fixed-size donor packet once; never trust a
	 * second user read or a shared-memory length/pointer. */
	packet = memdup_user(arg, RT_BUFFER_SIZE);
	if (IS_ERR(packet))
		return PTR_ERR(packet);
	memcpy(&len, packet, sizeof(len));
	if (!len || len > RT_BUFFER_SIZE - sizeof(len)) {
		rc = -EINVAL;
		goto free_packet;
	}
	samples = kmemdup(packet + sizeof(len), len, GFP_KERNEL);
	if (!samples) {
		rc = -ENOMEM;
		goto free_packet;
	}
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
	goto free_packet;

cleanup_fifo:
	if (!atomic_read(&play->fifo_status.is_busy)) {
		kvfree(fifo->samples);
		fifo->samples = NULL;
	}
	mutex_unlock(&play->lock);
stop:
	richtap_stop(chip);
	goto free_packet;
unlock_free:
	mutex_unlock(&play->lock);
free_samples:
	kfree(samples);
free_packet:
	kfree(packet);
	return rc;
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
		chip->richtap_gain = arg;
		break;
	case RT_RTP_MODE:
		rc = richtap_rtp(chip, (void __user *)arg);
		break;
	case RT_OFF_MODE:
	case RT_STOP_MODE:
		rc = richtap_stop(chip);
		break;
	default:
		/* No mmap, stream, frequency override or RAM commands yet. */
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
	}
}

static void richtap_unregister(struct haptics_chip *chip)
{
	mutex_lock(&rt_lock);
	if (rt_chip != chip) {
		mutex_unlock(&rt_lock);
		return;
	}
	if (rt_owner)
		richtap_stop(chip);
	rt_owner = NULL;
	rt_chip = NULL;
	mutex_unlock(&rt_lock);
	misc_deregister(&rt_misc);
}
