#define DT_DRV_COMPAT microchip_maxtouch

#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/init.h>
#include <zephyr/input/input.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/logging/log.h>

#include "input_maxtouch.h"

LOG_MODULE_REGISTER(maxtouch, CONFIG_INPUT_LOG_LEVEL);

static int mxt_seq_read(const struct device *dev, const uint16_t addr, void *buf,
                        const uint8_t len) {
    const struct mxt_config *config = dev->config;

    const uint16_t addr_lsb = sys_cpu_to_le16(addr);

    return i2c_write_read_dt(&config->bus, &addr_lsb, sizeof(addr_lsb), buf, len);
}

static int mxt_seq_write(const struct device *dev, const uint16_t addr, const void *buf,
                         const uint8_t len) {
    const struct mxt_config *config = dev->config;
    uint8_t tx_buf[128];

    if (len + 2 > sizeof(tx_buf)) {
        LOG_ERR("Write length %d exceeds buffer size", len);
        return -EINVAL;
    }

    const uint16_t addr_lsb = sys_cpu_to_le16(addr);
    memcpy(&tx_buf[0], &addr_lsb, 2);
    memcpy(&tx_buf[2], buf, len);

    return i2c_write_dt(&config->bus, tx_buf, len + 2);
}

static inline bool is_t100_report(const struct device *dev, int report_id) {
    const struct mxt_config *config = dev->config;
    struct mxt_data *data = dev->data;

    return (report_id >= data->t100_first_report_id + 2 &&
            report_id < data->t100_first_report_id + 2 + config->max_touch_points);
}

static void mxt_proc_message(const struct device *dev, const struct mxt_message *msg,
                             uint16_t *pending_fingers, bool *last_touch_status) {
    struct mxt_data *data = dev->data;

    if (msg->report_id == data->t6_command_processor_report_id) {
        uint8_t status = msg->data[0];
        LOG_INF("T6 Status Report: 0x%02x%s%s%s%s%s%s%s",
                status,
                status == 0 ? " OK" : "",
                (status & MXT_T6_STATUS_RESET) ? " RESET" : "",
                (status & MXT_T6_STATUS_OFL) ? " OFL" : "",
                (status & MXT_T6_STATUS_SIGERR) ? " SIGERR" : "",
                (status & MXT_T6_STATUS_CAL) ? " CAL" : "",
                (status & MXT_T6_STATUS_CFGERR) ? " CFGERR" : "",
                (status & MXT_T6_STATUS_COMSERR) ? " COMSERR" : "");
        return;
    }

    if (is_t100_report(dev, msg->report_id)) {
        uint8_t finger_idx = msg->report_id - data->t100_first_report_id - 2;
        bool pending_for_finger = (*pending_fingers & BIT(finger_idx)) != 0;

        uint8_t status = msg->data[0];
        bool detect = (status & MXT_T100_DETECT) != 0;
        uint8_t type = (status & MXT_T100_TYPE_MASK) >> 4;
        uint8_t event = status & MXT_T100_EVENT_MASK;
        uint16_t x_pos = msg->data[1] | (msg->data[2] << 8);
        uint16_t y_pos = msg->data[3] | (msg->data[4] << 8);

        data->t100_msg_count++;
        LOG_INF("T100 touch: rpt=%d finger=%d, detect=%d, type=%d, evt=%d, X=%d, Y=%d (status=0x%02x)",
                msg->report_id, finger_idx, detect, type, event, x_pos, y_pos, status);

        if (finger_idx < 5) {
            if (detect) {
                if (!data->finger_active[finger_idx]) {
                    data->finger_active[finger_idx] = true;
                    data->prev_x[finger_idx] = x_pos;
                    data->prev_y[finger_idx] = y_pos;
                    LOG_INF("Finger %d DOWN at (%d, %d)", finger_idx, x_pos, y_pos);
                } else {
                    int16_t dx = (int16_t)x_pos - data->prev_x[finger_idx];
                    int16_t dy = (int16_t)y_pos - data->prev_y[finger_idx];
                    data->prev_x[finger_idx] = x_pos;
                    data->prev_y[finger_idx] = y_pos;
                    if (dx != 0 || dy != 0) {
                        int rx = input_report_rel(dev, INPUT_REL_X, dx, false, K_NO_WAIT);
                        int ry = input_report_rel(dev, INPUT_REL_Y, dy, true, K_NO_WAIT);
                        data->rel_emit_count++;
                        LOG_INF("REL emit #%u: finger=%d dx=%d dy=%d (rx=%d ry=%d)",
                                data->rel_emit_count, finger_idx, dx, dy, rx, ry);
                    }
                }
            } else {
                if (data->finger_active[finger_idx]) {
                    data->finger_active[finger_idx] = false;
                    LOG_INF("Finger %d UP at (%d, %d) [totals: t100=%u rel=%u empty_irq=%u]",
                            finger_idx, x_pos, y_pos,
                            data->t100_msg_count, data->rel_emit_count, data->empty_irq_count);

                    if (!data->post_touch_diag_done) {
                        data->post_touch_diag_done = true;
                        if (data->t51_custom_address) {
                            uint8_t t51_8 = 0;
                            if (mxt_seq_read(dev, data->t51_custom_address + 8, &t51_8, 1) == 0) {
                                LOG_INF("DIAG post-touch T51+8=0x%02x", t51_8);
                            }
                        }
                        if (data->t100_multiple_touch_touchscreen_address) {
                            struct mxt_touch_multiscreen_t100 t100_now = {0};
                            uint8_t t100_len = (data->t100_size > 0 && data->t100_size <= sizeof(t100_now))
                                                   ? data->t100_size
                                                   : 62;
                            if (mxt_seq_read(dev, data->t100_multiple_touch_touchscreen_address,
                                             &t100_now, t100_len) == 0) {
                                LOG_INF("DIAG post-touch T100: ctrl=0x%02x cfg1=0x%02x tchevt=0x%02x movhysti=%d movhystn=%d",
                                        t100_now.ctrl, t100_now.cfg1, t100_now.tcheventcfg,
                                        sys_le16_to_cpu(t100_now.movhysti),
                                        sys_le16_to_cpu(t100_now.movhystn));
                            }
                        }
                    }
                }
            }
        }

        if (pending_for_finger) {
            input_report_key(dev, INPUT_BTN_TOUCH, *last_touch_status, true, K_FOREVER);
            *pending_fingers = 0;
        }
        WRITE_BIT(*pending_fingers, finger_idx, 1);
        *last_touch_status = detect;
        input_report_abs(dev, INPUT_ABS_MT_SLOT, finger_idx, false, K_FOREVER);
        input_report_abs(dev, INPUT_ABS_X, x_pos, false, K_FOREVER);
        input_report_abs(dev, INPUT_ABS_Y, y_pos, false, K_FOREVER);
        input_report_key(dev, INPUT_BTN_TOUCH, *last_touch_status, false, K_FOREVER);
    } else {
        LOG_INF("Other report: rpt_id=%d [0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x]",
                msg->report_id, msg->data[0], msg->data[1], msg->data[2],
                msg->data[3], msg->data[4], msg->data[5]);
    }
}

static int mxt_report_data(const struct device *dev) {
    struct mxt_data *data = dev->data;
    const struct mxt_config *config = dev->config;
    int ret;

    if (!data->t44_message_count_address || !data->t5_message_processor_address) {
        return 0;
    }

    int chg_before = gpio_pin_get_dt(&config->chg);

    /* T5 object size in the Object Table includes the 1-byte checksum.
     * In non-checksum mode (MSB of address = 0), the chip wraps its internal
     * read pointer to the next FIFO message before the checksum byte (at size - 1).
     */
    uint8_t read_len = (data->t5_max_message_size > 1 &&
                        data->t5_max_message_size - 1 <= sizeof(struct mxt_message))
                           ? (data->t5_max_message_size - 1)
                           : 10;

    uint8_t buf[1 + sizeof(struct mxt_message)] = {0};
    ret = mxt_seq_read(dev, data->t44_message_count_address, buf, 1 + read_len);
    if (ret < 0) {
        LOG_ERR("Failed to read T44: %d", ret);
        return 0;
    }

    int chg_after = gpio_pin_get_dt(&config->chg);
    uint8_t count = buf[0];
    struct mxt_message msg = {0};
    memcpy(&msg, &buf[1], read_len);

    LOG_DBG("T44 count=%d, first rpt_id=%d", count, msg.report_id);

    /* On some firmware (e.g. DualSense mXT144U), T44 reports 0 when exactly 1
     * message is queued even though T5 returns a valid report_id and clears CHG.
     * Treat the read as empty only when T5's report_id is invalid (0x00 or 0xFF).
     */
    if (msg.report_id == 0xFF || msg.report_id == 0x00) {
        if (chg_before != 0) {
            data->empty_irq_count++;
            data->empty_irq_since_msg++;
            if (data->empty_irq_since_msg <= 5) {
                LOG_INF("DIAG empty read #%u: CHG %d->%d, T44=%d, T5=[%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x]",
                        data->empty_irq_since_msg, chg_before, chg_after, count,
                        buf[1], buf[2], buf[3], buf[4], buf[5],
                        buf[6], buf[7], buf[8], buf[9], buf[10]);
                if (data->empty_irq_since_msg <= 3) {
                    uint8_t t5_direct[sizeof(struct mxt_message)] = {0};
                    if (mxt_seq_read(dev, data->t5_message_processor_address, t5_direct, read_len) == 0) {
                        LOG_INF("DIAG direct T5 read: [%02x %02x %02x %02x %02x %02x] (CHG=%d)",
                                t5_direct[0], t5_direct[1], t5_direct[2],
                                t5_direct[3], t5_direct[4], t5_direct[5],
                                gpio_pin_get_dt(&config->chg));
                    }
                    if (data->t34_custom_address) {
                        uint8_t t34_buf[16] = {0};
                        if (mxt_seq_read(dev, data->t34_custom_address, t34_buf, sizeof(t34_buf)) == 0) {
                            LOG_INF("DIAG T34[0..15]: %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x",
                                    t34_buf[0], t34_buf[1], t34_buf[2], t34_buf[3],
                                    t34_buf[4], t34_buf[5], t34_buf[6], t34_buf[7],
                                    t34_buf[8], t34_buf[9], t34_buf[10], t34_buf[11],
                                    t34_buf[12], t34_buf[13], t34_buf[14], t34_buf[15]);
                        }
                    }
                }
            }
        }
        return 0;
    }

    if (data->empty_irq_since_msg > 0) {
        LOG_INF("DIAG: %u empty CHG reads occurred before batch (T44=%d, first_rpt=%d)",
                data->empty_irq_since_msg, count, msg.report_id);
        data->empty_irq_since_msg = 0;
    }

    uint16_t pending_fingers = 0;
    bool last_touch_status = false;
    int messages_processed = 0;

    mxt_proc_message(dev, &msg, &pending_fingers, &last_touch_status);
    messages_processed++;

    uint8_t num_left = (count > 1) ? (count - 1) : 0;
    if (num_left > 15) {
        num_left = 15;
    }

    for (uint8_t m = 0; m < num_left; m++) {
        struct mxt_message rem_msg = {0};
        ret = mxt_seq_read(dev, data->t5_message_processor_address, &rem_msg, read_len);
        if (ret < 0 || rem_msg.report_id == 0xFF || rem_msg.report_id == 0x00) {
            break;
        }
        mxt_proc_message(dev, &rem_msg, &pending_fingers, &last_touch_status);
        messages_processed++;
    }

    if (pending_fingers != 0) {
        input_report_key(dev, INPUT_BTN_TOUCH, last_touch_status, true, K_FOREVER);
    }

    return messages_processed;
}

static void mxt_work_cb(struct k_work *work) {
    struct mxt_data *data = CONTAINER_OF(work, struct mxt_data, work);
    const struct mxt_config *config = data->dev->config;

    LOG_DBG("mxt_work_cb triggered, CHG=%d", gpio_pin_get_dt(&config->chg));

    int retries = 20;
    while (retries-- > 0) {
        if (mxt_report_data(data->dev) == 0) {
            break;
        }
        if (gpio_pin_get_dt(&config->chg) == 0) {
            break;
        }
    }

    if (gpio_pin_get_dt(&config->chg) == 1) {
        k_work_submit(&data->work);
    } else {
        /* Re-enable level interrupt once CHG line is de-asserted (idle) */
        gpio_pin_interrupt_configure_dt(&config->chg, GPIO_INT_LEVEL_ACTIVE);
    }
}

static void mxt_gpio_cb(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    struct mxt_data *data = CONTAINER_OF(cb, struct mxt_data, gpio_cb);
    const struct mxt_config *config = data->dev->config;

    /* Disable level interrupt while worker thread drains T5 messages */
    gpio_pin_interrupt_configure_dt(&config->chg, GPIO_INT_DISABLE);
    k_work_submit(&data->work);
}

static int mxt_load_object_table(const struct device *dev, struct mxt_information_block *info) {
    struct mxt_data *data = dev->data;
    int ret = 0;

    ret = mxt_seq_read(dev, MXT_REG_INFORMATION_BLOCK, info, sizeof(struct mxt_information_block));

    if (ret < 0) {
        LOG_ERR("Failed to load the info block: %d", ret);
        return ret;
    }

    LOG_HEXDUMP_DBG(info, sizeof(struct mxt_information_block), "info block");
    LOG_DBG("Found a maXTouch: family %d, variant %d, version %d. Matrix size: "
            "%d/%d and num of objects %d",
            info->family_id, info->variant_id, info->version, info->matrix_x_size,
            info->matrix_y_size, info->num_objects);

    uint8_t report_id = 1;
    uint16_t object_addr =
        sizeof(struct mxt_information_block); // Object table starts after the info block
    for (int i = 0; i < info->num_objects; i++) {
        struct mxt_object_table_element obj_table;

        ret = mxt_seq_read(dev, object_addr, &obj_table, sizeof(obj_table));
        if (ret < 0) {
            LOG_ERR("Failed to load object table %d: %d", i, ret);
            return ret;
        }

        uint16_t addr = sys_le16_to_cpu(obj_table.position);
        LOG_DBG("Obj %d: Type T%d at 0x%04x (size %d, instances %d, reports %d)", i, obj_table.type, addr,
                obj_table.size_minus_one + 1, obj_table.instances_minus_one + 1, obj_table.report_ids_per_instance);

        switch (obj_table.type) {
        case 2:
            data->t2_encryption_status_address = addr;
            break;
        case 5:
            data->t5_message_processor_address = addr;
            data->t5_max_message_size = obj_table.size_minus_one + 1;
            break;
        case 6:
            data->t6_command_processor_address = addr;
            data->t6_command_processor_report_id = report_id;
            break;
        case 7:
            data->t7_powerconfig_address = addr;
            data->t7_size = obj_table.size_minus_one + 1;
            break;
        case 8:
            data->t8_acquisitionconfig_address = addr;
            data->t8_size = obj_table.size_minus_one + 1;
            break;
        case 18:
            data->t18_commsconfig_address = addr;
            break;
        case 25:
            data->t25_self_test_address = addr;
            data->t25_self_test_report_id = report_id;
            break;
        case 34:
            data->t34_custom_address = addr;
            break;
        case 37:
            data->t37_diagnostic_debug_address = addr;
            break;
        case 42:
            data->t42_proci_touchsupression_address = addr;
            break;
        case 44:
            data->t44_message_count_address = addr;
            break;
        case 46:
            data->t46_cte_config_address = addr;
            break;
        case 47:
            data->t47_proci_stylus_address = addr;
            break;
        case 51:
            data->t51_custom_address = addr;
            data->t51_size = obj_table.size_minus_one + 1;
            break;
        case 56:
            data->t56_proci_shieldless_address = addr;
            break;
        case 65:
            data->t65_proci_lensbending_address = addr;
            break;
        case 70:
            data->t70_dynamicconfig_address = addr;
            data->t70_size = obj_table.size_minus_one + 1;
            data->t70_instances = obj_table.instances_minus_one + 1;
            break;
        case 72:
            data->t72_noisesuppression_address = addr;
            break;
        case 80:
            data->t80_proci_retransmissioncompensation_address = addr;
            break;
        case 100:
            data->t100_multiple_touch_touchscreen_address = addr;
            data->t100_first_report_id = report_id;
            data->t100_size = obj_table.size_minus_one + 1;
            data->t100_num_report_ids = obj_table.report_ids_per_instance;
            break;
        default:
            LOG_DBG("Unimplemented object type: %d", obj_table.type);
            break;
        }

        object_addr += sizeof(obj_table);
        report_id += obj_table.report_ids_per_instance * (obj_table.instances_minus_one + 1);
    }

    return 0;
}

static int mxt_load_config(const struct device *dev) {
    struct mxt_data *data = dev->data;
    const struct mxt_config *config = dev->config;
    int ret;

    if (data->t7_powerconfig_address && config->has_t7_config) {
        struct mxt_gen_powerconfig_t7 t7_conf = {0};
        uint8_t t7_len = (data->t7_size > 0 && data->t7_size <= sizeof(t7_conf))
                             ? data->t7_size
                             : sizeof(t7_conf);
        ret = mxt_seq_read(dev, data->t7_powerconfig_address, &t7_conf, t7_len);
        if (ret == 0) {
            if (config->idle_acq_time > 0) {
                t7_conf.idleacqint = config->idle_acq_time;
            }
            if (config->active_acq_time > 0) {
                t7_conf.actacqint = config->active_acq_time;
            }
            if (config->active_to_idle_timeout > 0) {
                t7_conf.actv2idleto = config->active_to_idle_timeout;
            }
            t7_conf.cfg |= (MXT_T7_CFG_ACTVPIPEEN | MXT_T7_CFG_IDLEPIPEEN);

            ret = mxt_seq_write(dev, data->t7_powerconfig_address, &t7_conf, t7_len);
            if (ret < 0) {
                LOG_ERR("Failed to set T7 config: %d", ret);
                return ret;
            }
        }
    }

    if (data->t8_acquisitionconfig_address && config->has_charge_time) {
        struct mxt_gen_acquisitionconfig_t8 t8_conf = {0};
        uint8_t t8_len = (data->t8_size > 0 && data->t8_size <= sizeof(t8_conf))
                             ? data->t8_size
                             : sizeof(t8_conf);
        ret = mxt_seq_read(dev, data->t8_acquisitionconfig_address, &t8_conf, t8_len);
        if (ret == 0) {
            t8_conf.chrgtime = config->charge_time;
            ret = mxt_seq_write(dev, data->t8_acquisitionconfig_address, &t8_conf, t8_len);
            if (ret < 0) {
                LOG_ERR("Failed to set T8 config: %d", ret);
                return ret;
            }
        }
    }

    if (data->t18_commsconfig_address) {
        uint8_t t18_buf[2] = {0};
        if (mxt_seq_read(dev, data->t18_commsconfig_address, t18_buf, sizeof(t18_buf)) == 0) {
            LOG_INF("DIAG T18 (0x%04x): ctrl=0x%02x (MODE=%d RETRIGEN=%d) cmd=0x%02x",
                    data->t18_commsconfig_address, t18_buf[0],
                    (t18_buf[0] & BIT(2)) ? 1 : 0, (t18_buf[0] & BIT(6)) ? 1 : 0, t18_buf[1]);
        }
    }

    if (data->t70_dynamicconfig_address && data->t70_size >= 10) {
        uint8_t enabled_t70 = 0;
        for (uint8_t inst = 0; inst < data->t70_instances; inst++) {
            uint8_t t70_buf[10] = {0};
            uint16_t inst_addr = data->t70_dynamicconfig_address + (inst * data->t70_size);
            if (mxt_seq_read(dev, inst_addr, t70_buf, sizeof(t70_buf)) == 0 && (t70_buf[0] & 0x01)) {
                uint16_t evt = t70_buf[1] | ((t70_buf[2] & 0x0F) << 8);
                uint16_t src = t70_buf[7] | (t70_buf[8] << 8);
                LOG_INF("DIAG T70[%d] ENABLED: ctrl=0x%02x evt=%d(host=%d) target=T%d[%d]+%d len=%d src=%d altsrc=%d",
                        inst, t70_buf[0], evt, (t70_buf[2] & 0x80) ? 1 : 0,
                        t70_buf[3], t70_buf[5], t70_buf[6], t70_buf[9] + 1, src,
                        (t70_buf[0] & BIT(2)) ? 1 : 0);
                enabled_t70++;
            }
        }
        LOG_INF("DIAG T70 scan complete: %d/%d instances enabled", enabled_t70, data->t70_instances);
    }

    if (data->t72_noisesuppression_address) {
        uint8_t t72_buf[16] = {0};
        if (mxt_seq_read(dev, data->t72_noisesuppression_address, t72_buf, sizeof(t72_buf)) == 0) {
            LOG_INF("DIAG T72 (0x%04x): ctrl=0x%02x cfg1=0x%02x cfg2=0x%02x minnlthr=%d minthradj=0x%02x nlthrlim=%d",
                    data->t72_noisesuppression_address, t72_buf[0], t72_buf[2], t72_buf[3],
                    t72_buf[10], t72_buf[14], t72_buf[15]);
        }
    }

#ifdef MXT_ENABLE_STYLUS
    if (data->t42_proci_touchsupression_address) {
        struct mxt_proci_touchsupression_t42 t42_conf = {0};

        t42_conf.ctrl = MXT_T42_CTRL_ENABLE | MXT_T42_CTRL_SHAPEEN;
        t42_conf.maxapprarea = 0;   // Default (0): suppress any touch that approaches >40 channels.
        t42_conf.maxtcharea = 0;    // Default (0): suppress any touch that covers >35 channels.
        t42_conf.maxnumtchs = 6;    // Suppress all touches if >6 are detected.
        t42_conf.supdist = 0;       // Default (0): Suppress all touches within 5 nodes of a suppressed large object detection.
        t42_conf.disthyst = 0;
        t42_conf.supstrength = 0;   // Default (0): suppression strength of 128.
        t42_conf.supextto = 0;      // Timeout to save power; set to 0 to disable.
        t42_conf.shapestrength = 0; // Default (0): shape suppression strength of 10, range [0, 31].
        t42_conf.maxscrnarea = 0;
        t42_conf.edgesupstrength = 0;
        t42_conf.cfg = 1;

        ret = mxt_seq_write(dev, data->t42_proci_touchsupression_address, &t42_conf, sizeof(t42_conf));
        if (ret < 0) {
            LOG_ERR("Failed to set T42 config: %d", ret);
            return ret;
        }
    }
#endif

    // Unlock T44/T5 FIFO readout if T51 is present (e.g., mXT144U at 0x04F9 + offset 8 = 0x0501).
    // Bit 7 (0x80) enables standard T44/T5 FIFO reporting while clearing Bit 3 (0x08) so CHG only
    // asserts when T5 messages are queued rather than on every 16 ms scan cycle.
    if (data->t51_custom_address) {
        uint16_t t51_unlock_addr = data->t51_custom_address + 8;
        uint8_t unlock_val = 0x80;
        ret = mxt_seq_write(dev, t51_unlock_addr, &unlock_val, 1);
        if (ret < 0) {
            LOG_ERR("Failed to write T51+8 (0x%04x): %d", t51_unlock_addr, ret);
            return ret;
        }
        LOG_INF("Unlocked T44/T5 message reporting via T51+8 (0x%04x = 0x%02x)", t51_unlock_addr, unlock_val);
    }

    if (data->t100_multiple_touch_touchscreen_address) {
        struct mxt_touch_multiscreen_t100 t100_conf = {0};
        uint8_t t100_len = (data->t100_size > 0 && data->t100_size <= sizeof(t100_conf))
                               ? data->t100_size
                               : 62;

        ret = mxt_seq_read(dev, data->t100_multiple_touch_touchscreen_address, &t100_conf, t100_len);
        if (ret < 0) {
            LOG_ERR("Failed to load initial T100 config: %d", ret);
            return ret;
        }

        LOG_INF("Initial T100 (len=%d, rpt_first=%d, rpt_cnt=%d): ctrl=0x%02x cfg1=0x%02x scraux=0x%02x tchaux=0x%02x tchevt=0x%02x numtch=%d",
                t100_len, data->t100_first_report_id, data->t100_num_report_ids,
                t100_conf.ctrl, t100_conf.cfg1, t100_conf.scraux, t100_conf.tchaux,
                t100_conf.tcheventcfg, t100_conf.numtch);
        LOG_INF("Initial T100 geom: X=%d..%d(clip=%d/%d rng=%d) Y=%d..%d(clip=%d/%d rng=%d)",
                t100_conf.xorigin, t100_conf.xsize, (int8_t)t100_conf.xlocip, (int8_t)t100_conf.xhiclip,
                sys_le16_to_cpu(t100_conf.xrange),
                t100_conf.yorigin, t100_conf.ysize, (int8_t)t100_conf.ylocip, (int8_t)t100_conf.yhiclip,
                sys_le16_to_cpu(t100_conf.yrange));
        LOG_INF("Initial T100 sens/mov: gain=%d tchthr=%d tchhyst=%d intthr=%d jumplim=%d movfilt=0x%02x movsm=%d movpred=%d movhysti=%d movhystn=%d",
                t100_conf.gain, t100_conf.tchthr, t100_conf.tchhyst, t100_conf.intthr,
                t100_conf.jumplimit, t100_conf.movfilter, t100_conf.movsmooth, t100_conf.movpred,
                sys_le16_to_cpu(t100_conf.movhysti), sys_le16_to_cpu(t100_conf.movhystn));
        LOG_HEXDUMP_INF(&t100_conf, t100_len, "DIAG Raw T100");

        bool t100_modified = false;

        // Ensure touch scanning, report generation, and object enable are active
        uint8_t req_ctrl = MXT_T100_CTRL_ENABLE | MXT_T100_CTRL_RPTEN | MXT_T100_CTRL_SCANEN;
        if ((t100_conf.ctrl & req_ctrl) != req_ctrl) {
            t100_conf.ctrl |= req_ctrl;
            t100_modified = true;
        }

        // TCHEVENTCFG bits are disable flags (DISMOVE, DISSUP, DISUNSUP, DISUP, DISDOWN);
        // ensure all touch events (especially MOVE) are enabled (0x00).
        if (t100_conf.tcheventcfg != 0x00) {
            t100_conf.tcheventcfg = 0x00;
            t100_modified = true;
        }

        // Disable coordinate position locking inside clipping boundaries (DISLOCK = Bit 4)
        if ((t100_conf.cfg1 & MXT_T100_CFG_DISLOCK) == 0) {
            t100_conf.cfg1 |= MXT_T100_CFG_DISLOCK;
            t100_modified = true;
        }

        uint8_t desired_numtch = (config->max_touch_points > 0) ? config->max_touch_points : 5;
        if (t100_conf.numtch != desired_numtch) {
            t100_conf.numtch = desired_numtch;
            t100_modified = true;
        }

        if ((t100_conf.tchaux & 0x01) == 0) {
            t100_conf.tchaux |= 0x01;
            t100_modified = true;
        }

        if (config->repeat_each_cycle >= 0) {
            bool want = (config->repeat_each_cycle != 0);
            bool have = (t100_conf.cfg1 & MXT_T100_CFG_RPTEACHCYCLE) != 0;
            if (want != have) {
                WRITE_BIT(t100_conf.cfg1, 0, want);
                t100_modified = true;
            }
        }
        if (config->swap_xy >= 0) {
            bool want = (config->swap_xy != 0);
            bool have = (t100_conf.cfg1 & MXT_T100_CFG_SWITCHXY) != 0;
            if (want != have) {
                WRITE_BIT(t100_conf.cfg1, 5, want);
                t100_modified = true;
            }
        }
        if (config->invert_x >= 0) {
            bool want = (config->invert_x != 0);
            bool have = (t100_conf.cfg1 & MXT_T100_CFG_INVERTX) != 0;
            if (want != have) {
                WRITE_BIT(t100_conf.cfg1, 7, want);
                t100_modified = true;
            }
        }
        if (config->invert_y >= 0) {
            bool want = (config->invert_y != 0);
            bool have = (t100_conf.cfg1 & MXT_T100_CFG_INVERTY) != 0;
            if (want != have) {
                WRITE_BIT(t100_conf.cfg1, 6, want);
                t100_modified = true;
            }
        }

        if (t100_modified) {
            ret = mxt_seq_write(dev, data->t100_multiple_touch_touchscreen_address, &t100_conf, t100_len);
            if (ret < 0) {
                LOG_ERR("Failed to set T100 config: %d", ret);
                return ret;
            }
        }
    }

    if (data->t6_command_processor_address) {
        uint8_t cal = 1;
        ret = mxt_seq_write(dev, data->t6_command_processor_address + 2, &cal, 1);
        if (ret < 0) {
            LOG_ERR("Failed to send T6 calibrate command: %d", ret);
        }
    }

    return 0;
}

static int mxt_init(const struct device *dev) {
    struct mxt_data *data = dev->data;
    const struct mxt_config *config = dev->config;
    int ret;

    data->dev = dev;

    if (!i2c_is_ready_dt(&config->bus)) {
        LOG_ERR("i2c bus isn't ready!");
        return -EIO;
    }

    LOG_INF("maxtouch diag-v2 init: DT max_pts=%d rpt_cyc=%d swap=%d inv_x=%d inv_y=%d has_t7=%d has_chrg=%d",
            config->max_touch_points, config->repeat_each_cycle, config->swap_xy,
            config->invert_x, config->invert_y, config->has_t7_config, config->has_charge_time);

    struct mxt_information_block info = {0};
    ret = mxt_load_object_table(dev, &info);
    if (ret < 0) {
        LOG_ERR("Failed to load the object table: %d", ret);
        return -EIO;
    }

    LOG_INF("DIAG info: fam=0x%02x var=0x%02x ver=0x%02x build=0x%02x mat=%dx%d objs=%d T44=0x%04x T5=0x%04x(sz=%d) T34=0x%04x T51=0x%04x(sz=%d)",
            info.family_id, info.variant_id, info.version, info.build,
            info.matrix_x_size, info.matrix_y_size, info.num_objects,
            data->t44_message_count_address, data->t5_message_processor_address,
            data->t5_max_message_size, data->t34_custom_address,
            data->t51_custom_address, data->t51_size);

    gpio_pin_configure_dt(&config->chg, GPIO_INPUT);
    gpio_init_callback(&data->gpio_cb, mxt_gpio_cb, BIT(config->chg.pin));
    ret = gpio_add_callback(config->chg.port, &data->gpio_cb);
    if (ret < 0) {
        LOG_ERR("Failed to set DR callback: %d", ret);
        return -EIO;
    }

    k_work_init(&data->work, mxt_work_cb);

    /* Hold CHG interrupt disabled until T51 unlock and calibration messages are drained */
    ret = gpio_pin_interrupt_configure_dt(&config->chg, GPIO_INT_DISABLE);
    if (ret < 0) {
        LOG_ERR("Failed to configure interrupt for CHG pin %d", ret);
        return -EIO;
    }

    ret = mxt_load_config(dev);
    if (ret < 0) {
        LOG_ERR("Failed to load default config: %d", ret);
        return -EIO;
    }

    /* Wait for T6 calibration to complete and drain initial T44/T5 messages so CHG returns to idle */
    if (data->t6_command_processor_address) {
        int cal_wait_ms = 300;
        while (cal_wait_ms > 0) {
            k_msleep(20);
            cal_wait_ms -= 20;

            int processed = mxt_report_data(dev);
            if (gpio_pin_get_dt(&config->chg) == 0 && (processed > 0 || cal_wait_ms <= 160)) {
                break;
            }
        }

        /* Re-read key registers after calibration to detect if T70 reverted our settings */
        if (data->t51_custom_address) {
            uint8_t t51_all[13] = {0};
            uint8_t t51_len = (data->t51_size > 0 && data->t51_size <= sizeof(t51_all))
                                  ? data->t51_size
                                  : sizeof(t51_all);
            if (mxt_seq_read(dev, data->t51_custom_address, t51_all, t51_len) == 0) {
                LOG_HEXDUMP_INF(t51_all, t51_len, "DIAG post-cal T51");
            }
        }
        if (data->t7_powerconfig_address) {
            uint8_t t7_now[7] = {0};
            uint8_t t7_len = (data->t7_size > 0 && data->t7_size <= sizeof(t7_now)) ? data->t7_size : 5;
            if (mxt_seq_read(dev, data->t7_powerconfig_address, t7_now, t7_len) == 0) {
                LOG_INF("DIAG post-cal T7 (len=%d): idle=%d act=%d to=%d cfg=0x%02x cfg2=0x%02x",
                        t7_len, t7_now[0], t7_now[1], t7_now[2], t7_now[3], t7_now[4]);
            }
        }
        if (data->t100_multiple_touch_touchscreen_address) {
            struct mxt_touch_multiscreen_t100 t100_now = {0};
            uint8_t t100_len = (data->t100_size > 0 && data->t100_size <= sizeof(t100_now))
                                   ? data->t100_size
                                   : 62;
            if (mxt_seq_read(dev, data->t100_multiple_touch_touchscreen_address, &t100_now, t100_len) == 0) {
                LOG_INF("DIAG post-cal T100: ctrl=0x%02x cfg1=0x%02x tchevt=0x%02x numtch=%d movhysti=%d movhystn=%d",
                        t100_now.ctrl, t100_now.cfg1, t100_now.tcheventcfg, t100_now.numtch,
                        sys_le16_to_cpu(t100_now.movhysti), sys_le16_to_cpu(t100_now.movhystn));
            }
        }
    }

    ret = gpio_pin_interrupt_configure_dt(&config->chg, GPIO_INT_LEVEL_ACTIVE);
    if (ret < 0) {
        LOG_ERR("Failed to enable level interrupt for CHG pin %d", ret);
        return -EIO;
    }

    if (gpio_pin_get_dt(&config->chg) != 0) {
        gpio_pin_interrupt_configure_dt(&config->chg, GPIO_INT_DISABLE);
        k_work_submit(&data->work);
    }

    return 0;
}

#define MXT_INST(n)                                                                                     \
    static struct mxt_data mxt_data_##n;                                                                \
    static const struct mxt_config mxt_config_##n = {                                                   \
        .bus = I2C_DT_SPEC_INST_GET(n),                                                                 \
        .chg = GPIO_DT_SPEC_GET_OR(DT_DRV_INST(n), chg_gpios, {}),                                      \
        .max_touch_points = DT_INST_PROP_OR(n, max_touch_points, 5),                                    \
        .idle_acq_time = DT_INST_PROP_OR(n, idle_acq_time_ms, 0),                                       \
        .active_acq_time = DT_INST_PROP_OR(n, active_acq_time_ms, 0),                                   \
        .active_to_idle_timeout = DT_INST_PROP_OR(n, active_to_idle_timeout_ms, 0),                     \
        .has_t7_config = DT_INST_NODE_HAS_PROP(n, idle_acq_time_ms) ||                                  \
                         DT_INST_NODE_HAS_PROP(n, active_acq_time_ms) ||                                \
                         DT_INST_NODE_HAS_PROP(n, active_to_idle_timeout_ms),                           \
        .repeat_each_cycle = DT_INST_PROP_OR(n, repeat_each_cycle, -1),                                 \
        .swap_xy = DT_INST_PROP_OR(n, swap_xy, -1),                                                     \
        .invert_x = DT_INST_PROP_OR(n, invert_x, -1),                                                   \
        .invert_y = DT_INST_PROP_OR(n, invert_y, -1),                                                   \
        .sensor_width = DT_INST_PROP(n, sensor_width),                                                  \
        .sensor_height = DT_INST_PROP_OR(n, sensor_height, 0),                                          \
        .touch_threshold = DT_INST_PROP_OR(n, touch_threshold, 18),                                     \
        .touch_hysteresis = DT_INST_PROP_OR(n, touch_hysteresis, 8),                                    \
        .internal_touch_threshold = DT_INST_PROP_OR(n, internal_touch_threshold, 10),                   \
        .internal_touch_hysteresis = DT_INST_PROP_OR(n, internal_touch_hysteresis, 4),                  \
        .gain = DT_INST_PROP_OR(n, gain, 4),                                                            \
        .charge_time = DT_INST_PROP_OR(n, charge_time, 0),                                              \
        .has_charge_time = DT_INST_NODE_HAS_PROP(n, charge_time),                                       \
        .allowed_measurement_types = DT_INST_PROP_OR(n, allowed_measurement_types, 3),                  \
        .active_syncs_per_x = DT_INST_PROP_OR(n, active_syncs_per_x, 20),                               \
        .idle_syncs_per_x = DT_INST_PROP_OR(n, idle_syncs_per_x, 20),                                   \
        .retransmission_compensation_disable = DT_INST_PROP(n, retransmission_compensation_disable),    \
    };                                                                                                  \
    DEVICE_DT_INST_DEFINE(n, mxt_init, NULL, &mxt_data_##n, &mxt_config_##n, POST_KERNEL,               \
                          CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(MXT_INST)
