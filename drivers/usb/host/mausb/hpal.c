// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 - 2021 DisplayLink (UK) Ltd.
 */
#include "hpal.h"

#include <linux/circ_buf.h>
#include <net/net_namespace.h>

#include "hcd.h"
#include "hpal_data.h"
#include "utils.h"

#define MAUSB_DELETE_MADEV_TIMEOUT_MS 3000

struct mss mss;

static int mausb_start_connection_timer(struct mausb_device *dev);
static int mausb_power_state_cb(struct notifier_block *nb, unsigned long action,
				void *data);
static void mausb_signal_empty_mss(void);
static void mausb_remove_madev_from_list(u8 madev_addr);
static void mausb_execute_urb_dequeue(struct work_struct *dequeue_work);
static int mausb_start_heartbeat_timer(void);
static void mausb_set_data_channel(struct mausb_device *ma_dev,
				   enum mausb_channel channel,
				   struct mausb_ip_ctx *ip_ctx);

static inline struct mausb_urb_ctx *__mausb_find_urb_in_tree(struct urb *urb)
{
	struct rb_node *node = mhcd->mausb_urbs.rb_node;

	while (node) {
		struct mausb_urb_ctx *urb_ctx =
		    rb_entry(node, struct mausb_urb_ctx, rb_node);

		if (urb < urb_ctx->urb)
			node = urb_ctx->rb_node.rb_left;
		else if (urb > urb_ctx->urb)
			node = urb_ctx->rb_node.rb_right;
		else
			return urb_ctx;
	}
	return NULL;
}

static void mausb_urb_ctx_release(struct kref *kref)
{
	struct mausb_urb_ctx *urb_ctx =
		container_of(kref, struct mausb_urb_ctx, refcount);
	struct urb *urb = urb_ctx->urb;
	bool giveback = urb_ctx->giveback;
	int status = urb_ctx->giveback_status;

	mausb_uninit_data_iterator(&urb_ctx->iterator);
	kfree(urb_ctx);

	if (giveback) {
		unsigned long flags;

		spin_lock_irqsave(&mhcd->lock, flags);
		usb_hcd_unlink_urb_from_ep(urb->hcpriv, urb);
		spin_unlock_irqrestore(&mhcd->lock, flags);

		atomic_dec(&urb->use_count);
		usb_hcd_giveback_urb(urb->hcpriv, urb, status);
	}
}

void mausb_put_urb_ctx(struct mausb_urb_ctx *urb_ctx)
{
	if (urb_ctx)
		kref_put(&urb_ctx->refcount, mausb_urb_ctx_release);
}

/*
 * Exclusive to the single caller that removed urb_ctx from mhcd->mausb_urbs.
 * Keep urb->status at -EINPROGRESS until usb_hcd_giveback_urb() runs;
 * kref_put() release/acquire ordering publishes actual_length and giveback*.
 */
void mausb_complete_urb_ctx(struct mausb_urb_ctx *urb_ctx,
			    u32 actual_length, int status)
{
	struct urb *urb = urb_ctx->urb;

	urb->actual_length = min(actual_length, urb->transfer_buffer_length);
	urb_ctx->giveback_status = status;
	urb_ctx->giveback = true;
	mausb_put_urb_ctx(urb_ctx);
}

struct mausb_urb_ctx *mausb_get_urb_ctx(struct mausb_device *dev,
					struct urb *urb)
{
	unsigned long flags;
	struct mausb_urb_ctx *urb_ctx;

	if (!dev || !urb)
		return NULL;

	spin_lock_irqsave(&mhcd->lock, flags);
	urb_ctx = __mausb_find_urb_in_tree(urb);
	if (urb_ctx && urb_ctx->dev != dev)
		urb_ctx = NULL;
	if (urb_ctx)
		kref_get(&urb_ctx->refcount);
	spin_unlock_irqrestore(&mhcd->lock, flags);

	return urb_ctx;
}

static int mausb_insert_urb_ctx_in_tree(struct mausb_urb_ctx *urb_ctx)
{
	struct rb_node **new_node = &mhcd->mausb_urbs.rb_node;
	struct rb_node *parent = NULL;
	struct mausb_urb_ctx *current_urb = NULL;

	while (*new_node) {
		parent = *new_node;
		current_urb = rb_entry(*new_node, struct mausb_urb_ctx,
				       rb_node);

		if (urb_ctx->urb < current_urb->urb)
			new_node = &((*new_node)->rb_left);
		else if (urb_ctx->urb > current_urb->urb)
			new_node = &((*new_node)->rb_right);
		else
			return -EEXIST;
	}
	rb_link_node(&urb_ctx->rb_node, parent, new_node);
	rb_insert_color(&urb_ctx->rb_node, &mhcd->mausb_urbs);
	return 0;
}

static void mausb_delete_urb_ctx_from_tree(struct mausb_urb_ctx *urb_ctx)
{
	rb_erase(&urb_ctx->rb_node, &mhcd->mausb_urbs);
}

static struct mausb_urb_ctx *mausb_create_urb_ctx(struct mausb_device *dev,
						  struct urb *urb, int *status)
{
	struct mausb_urb_ctx *urb_ctx = NULL;

	if (!urb) {
		dev_err(mausb_host_dev.this_device, "Urb is NULL");
		*status = -EINVAL;
		return NULL;
	}

	urb_ctx = kzalloc(sizeof(*urb_ctx), GFP_ATOMIC);
	if (!urb_ctx) {
		*status = -ENOMEM;
		return NULL;
	}

	urb_ctx->urb = urb;
	urb_ctx->dev = dev;
	kref_init(&urb_ctx->refcount);
	INIT_WORK(&urb_ctx->work, mausb_execute_urb_dequeue);

	return urb_ctx;
}

static bool mausb_return_urb_ctx_to_tree(struct mausb_urb_ctx *urb_ctx,
					 bool link_urb_to_ep)
{
	unsigned long flags;
	int status;

	if (!urb_ctx)
		return false;

	spin_lock_irqsave(&mhcd->lock, flags);
	if (link_urb_to_ep) {
		status = usb_hcd_link_urb_to_ep(urb_ctx->urb->hcpriv,
						urb_ctx->urb);
		if (status) {
			spin_unlock_irqrestore(&mhcd->lock, flags);
			dev_err(mausb_host_dev.this_device, "Error %d while linking urb to hcd_endpoint",
				status);
			return false;
		}
	}

	if (mausb_insert_urb_ctx_in_tree(urb_ctx)) {
		if (link_urb_to_ep)
			usb_hcd_unlink_urb_from_ep(urb_ctx->urb->hcpriv,
						   urb_ctx->urb);
		spin_unlock_irqrestore(&mhcd->lock, flags);
		dev_err(mausb_host_dev.this_device, "Urb_ctx insertion failed");
		return false;
	}

	spin_unlock_irqrestore(&mhcd->lock, flags);

	return true;
}

static void mausb_complete_urbs_from_tree(struct mausb_device *dev)
{
	struct rb_node *node;
	unsigned long flags;

	dev_dbg(mausb_host_dev.this_device, "Completing all urbs from tree");

	spin_lock_irqsave(&mhcd->lock, flags);

rescan:
	for (node = rb_first(&mhcd->mausb_urbs); node; node = rb_next(node)) {
		struct mausb_urb_ctx *urb_ctx =
			rb_entry(node, struct mausb_urb_ctx, rb_node);
		struct urb *current_urb = urb_ctx->urb;

		if (urb_ctx->dev != dev)
			continue;

		mausb_delete_urb_ctx_from_tree(urb_ctx);
		spin_unlock_irqrestore(&mhcd->lock, flags);

		/* Prepare urb for completion */
		dev_dbg(mausb_host_dev.this_device, "Completing urb=%p",
			current_urb);
		mausb_complete_urb_ctx(urb_ctx, 0, -EPROTO);

		spin_lock_irqsave(&mhcd->lock, flags);
		goto rescan;
	}

	spin_unlock_irqrestore(&mhcd->lock, flags);

	dev_dbg(mausb_host_dev.this_device, "Completed all urbs from tree");
}

int mausb_dequeue_urb_from_tree(struct usb_hcd *hcd, struct urb *urb,
				int status,
				struct mausb_urb_ctx **urb_ctx_out)
{
	struct mausb_urb_ctx *urb_ctx;
	unsigned long flags;
	int ret;

	*urb_ctx_out = NULL;
	if (!urb) {
		dev_warn(mausb_host_dev.this_device, "URB is NULL");
		return -EINVAL;
	}

	spin_lock_irqsave(&mhcd->lock, flags);
	ret = usb_hcd_check_unlink_urb(hcd, urb, status);
	if (ret) {
		spin_unlock_irqrestore(&mhcd->lock, flags);
		return ret;
	}

	urb_ctx = __mausb_find_urb_in_tree(urb);
	if (urb_ctx)
		mausb_delete_urb_ctx_from_tree(urb_ctx);
	spin_unlock_irqrestore(&mhcd->lock, flags);

	*urb_ctx_out = urb_ctx;
	return 0;
}

/* After this call only valid thing to do with urb_ctx is to complete it. */
struct mausb_urb_ctx *mausb_delete_urb_from_tree(struct mausb_device *dev,
						 struct urb *urb)
{
	struct mausb_urb_ctx *urb_ctx;
	unsigned long flags;

	if (!dev || !urb) {
		dev_warn(mausb_host_dev.this_device, "URB is NULL");
		return NULL;
	}

	spin_lock_irqsave(&mhcd->lock, flags);

	urb_ctx = __mausb_find_urb_in_tree(urb);
	if (!urb_ctx || urb_ctx->dev != dev) {
		dev_warn(mausb_host_dev.this_device, "Urb=%p not in tree", urb);
		spin_unlock_irqrestore(&mhcd->lock, flags);
		return NULL;
	}

	mausb_delete_urb_ctx_from_tree(urb_ctx);

	spin_unlock_irqrestore(&mhcd->lock, flags);

	dev_vdbg(&urb->dev->dev, "Urb=%p is removed from tree", urb);

	return urb_ctx;
}

int mausb_register_recv_buf(struct mausb_device *dev, void *buf, u32 *id)
{
	int ret;

	ret = xa_alloc_cyclic(&dev->recv_buf_xa, id, buf,
			      XA_LIMIT(1, U32_MAX), &dev->recv_buf_next_id,
			      GFP_KERNEL);
	/* xa_alloc_cyclic() returns 1 on wrap; callers expect 0 on success. */
	return ret < 0 ? ret : 0;
}

static void *mausb_take_recv_buf(struct mausb_device *dev, uintptr_t token)
{
	if (!token || token != (u32)token)
		return NULL;

	return xa_erase(&dev->recv_buf_xa, (unsigned long)token);
}

static void mausb_destroy_recv_buf_xa(struct mausb_device *dev)
{
	unsigned long index;
	void *buf;

	xa_for_each(&dev->recv_buf_xa, index, buf) {
		xa_erase(&dev->recv_buf_xa, index);
		kfree(buf);
	}
	xa_destroy(&dev->recv_buf_xa);
}

void mausb_release_event_resources(struct mausb_device *dev,
				   struct mausb_event *event)
{
	kfree(mausb_take_recv_buf(dev, event->data.recv_buf));
}

static void mausb_iterator_reset(struct mausb_device *dev,
				 struct mausb_event *event)
{
	struct urb	     *urb = (struct urb *)event->data.urb;
	struct mausb_urb_ctx *urb_ctx;

	urb_ctx = mausb_get_urb_ctx(dev, urb);

	if (urb_ctx) {
		mausb_reset_data_iterator(&urb_ctx->iterator);
		mausb_put_urb_ctx(urb_ctx);
	}
}

static void mausb_iterator_seek(struct mausb_device *dev,
				struct mausb_event *event)
{
	struct urb	     *urb = (struct urb *)event->data.urb;
	struct mausb_urb_ctx *urb_ctx;

	urb_ctx = mausb_get_urb_ctx(dev, urb);

	if (urb_ctx) {
		mausb_data_iterator_seek(&urb_ctx->iterator,
					 event->data.iterator_seek_delta);
		mausb_put_urb_ctx(urb_ctx);
	}
}

void mausb_complete_urb(struct mausb_device *dev, struct mausb_event *event)
{
	struct urb *urb = (struct urb *)event->data.urb;
	u32 transfer_size = READ_ONCE(event->data.transfer_size);
	u32 rem_transfer_size = READ_ONCE(event->data.rem_transfer_size);
	u32 actual_length = 0;

	dev_vdbg(mausb_host_dev.this_device, "URB complete request, transfer_size=%d, rem_transfer_size=%d, status=%d",
		 transfer_size, rem_transfer_size, event->status);
	if (transfer_size >= rem_transfer_size)
		actual_length = transfer_size - rem_transfer_size;
	mausb_complete_request(dev, urb, actual_length, event->status);
}

static void mausb_delete_ma_dev(struct mausb_device *dev,
				struct mausb_event *event)
{
	mausb_signal_event(dev, event, event->mgmt.delete_ma_dev.event_id);
}

static void mausb_process_user_finished(struct mausb_device *dev,
					struct mausb_event *event)
{
	complete(&dev->user_finished_event);
}

static int mausb_send_mgmt_msg(struct mausb_device *dev,
			       struct mausb_event *event)
{
	char hdr_buf[sizeof(event->mgmt.mgmt_hdr.hdr)] __aligned(4);
	struct mausb_kvec_data_wrapper wrapper;
	struct kvec kvec;
	struct ma_usb_hdr_common *hdr;
	int status;

	memcpy(hdr_buf, event->mgmt.mgmt_hdr.hdr, sizeof(hdr_buf));
	hdr = (struct ma_usb_hdr_common *)hdr_buf;

	if (hdr->length < sizeof(*hdr) || hdr->length > sizeof(hdr_buf)) {
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Invalid MGMT message length: %u",
				    hdr->length);
		return -EINVAL;
	}

	dev_vdbg(mausb_host_dev.this_device, "Sending event=%d, type=%d",
		 event->type, hdr->type);

	kvec.iov_base	 = hdr_buf;
	kvec.iov_len	 = hdr->length;
	wrapper.kvec	 = &kvec;
	wrapper.kvec_num = 1;
	wrapper.length	 = hdr->length;

	/* Pair with smp_store_release() in mausb_init_ip_ctx(). */
	status = mausb_ip_send(smp_load_acquire(&dev->mgmt_channel), &wrapper);
	if (status < 0) {
		dev_err(mausb_host_dev.this_device, "Send failed. Disconnecting... status=%d",
			status);
		queue_work(dev->workq, &dev->socket_disconnect_work);
		queue_work(dev->workq, &dev->hcd_disconnect_work);
	}

	return status;
}

static int mausb_get_first_free_port_number(u8 *port_number)
{
	(*port_number) = 0;
	while ((mhcd->connected_ports & (1 << *port_number)) != 0 &&
	       *port_number < NUMBER_OF_PORTS)
		++(*port_number);

	if (*port_number == NUMBER_OF_PORTS)
		return -EINVAL;

	mhcd->connected_ports |= (1 << *port_number);

	return 0;
}

static inline void mausb_port_has_changed_event(struct mausb_device *dev,
						struct mausb_event *event)
{
	struct usb_hcd *hcd;
	struct usb_hcd *hs_hcd = NULL;
	int status;
	u8 port_number;
	unsigned long flags;

	spin_lock_irqsave(&mhcd->lock, flags);
	if (dev->disconnecting || dev->dev_connected) {
		spin_unlock_irqrestore(&mhcd->lock, flags);
		return;
	}

	status = mausb_get_first_free_port_number(&port_number);
	if (status < 0) {
		dev->disconnecting = true;
		spin_unlock_irqrestore(&mhcd->lock, flags);
		dev_err(mausb_host_dev.this_device, "There is no free port, schedule delete ma_dev");
		queue_work(dev->workq, &dev->socket_disconnect_work);
		return;
	}

	dev->dev_type	   = READ_ONCE(event->port_changed.dev_type);
	dev->dev_speed	   = READ_ONCE(event->port_changed.dev_speed);
	dev->lse	   = READ_ONCE(event->port_changed.lse);
	dev->dev_connected = 1;
	dev->port_number   = port_number;

	hcd = mausb_port_has_changed_locked(dev->dev_type, dev->dev_speed, dev);
	if ((enum mausb_device_type)dev->dev_type == USB30HUB)
		hs_hcd = mausb_port_has_changed_locked(USB20HUB, HIGH_SPEED,
						       dev);

	spin_unlock_irqrestore(&mhcd->lock, flags);

	if (hcd)
		usb_hcd_poll_rh_status(hcd);
	if (hs_hcd && hs_hcd != hcd)
		usb_hcd_poll_rh_status(hs_hcd);
}

static void mausb_complete_timeout_event(struct mausb_device *dev,
					 struct mausb_event *event)
{
	dev_vdbg(mausb_host_dev.this_device, "Event type=%d, event_id=%llu",
		 event->type, event->mgmt.mgmt_req_timedout.event_id);
	mausb_signal_event(dev, event, event->mgmt.mgmt_req_timedout.event_id);
}

static void mausb_process_event(struct mausb_device *dev,
				struct mausb_event *event)
{
	dev_vdbg(mausb_host_dev.this_device, "Process event of type=%d",
		 event->type);

	switch (event->type) {
	case MAUSB_EVENT_TYPE_USB_DEV_HANDLE:
		mausb_usbdevhandle_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_EP_HANDLE:
		mausb_ephandle_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_EP_HANDLE_ACTIVATE:
		mausb_epactivate_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_EP_HANDLE_INACTIVATE:
		mausb_epinactivate_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_EP_HANDLE_RESET:
		mausb_epreset_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_EP_HANDLE_DELETE:
		mausb_epdelete_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_MODIFY_EP0:
		mausb_modifyep0_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_SET_USB_DEV_ADDRESS:
		mausb_setusbdevaddress_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_UPDATE_DEV:
		mausb_updatedev_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_USB_DEV_RESET:
		mausb_usbdevreset_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_CANCEL_TRANSFER:
		mausb_canceltransfer_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_CLEAR_TRANSFERS:
		mausb_cleartransfers_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_PORT_CHANGED:
		mausb_port_has_changed_event(dev, event);
		break;
	case MAUSB_EVENT_TYPE_DEV_DISCONNECT:
		mausb_devdisconnect_event_from_user(dev, event);
		break;
	case MAUSB_EVENT_TYPE_PING:
	case MAUSB_EVENT_TYPE_SEND_MGMT_MSG:
		mausb_send_mgmt_msg(dev, event);
		break;
	case MAUSB_EVENT_TYPE_SEND_DATA_MSG:
		mausb_send_data_msg(dev, event);
		break;
	case MAUSB_EVENT_TYPE_RECEIVED_DATA_MSG:
		mausb_receive_data_msg(dev, event);
		break;
	case MAUSB_EVENT_TYPE_URB_COMPLETE:
		mausb_complete_urb(dev, event);
		break;
	case MAUSB_EVENT_TYPE_SEND_ACK:
		mausb_send_transfer_ack(dev, event);
		mausb_release_event_resources(dev, event);
		break;
	case MAUSB_EVENT_TYPE_ITERATOR_RESET:
		mausb_iterator_reset(dev, event);
		break;
	case MAUSB_EVENT_TYPE_ITERATOR_SEEK:
		mausb_iterator_seek(dev, event);
		break;
	case MAUSB_EVENT_TYPE_DELETE_MA_DEV:
		mausb_delete_ma_dev(dev, event);
		break;
	case MAUSB_EVENT_TYPE_USER_FINISHED:
		mausb_process_user_finished(dev, event);
		break;
	case MAUSB_EVENT_TYPE_RELEASE_EVENT_RESOURCES:
		mausb_release_event_resources(dev, event);
		break;
	case MAUSB_EVENT_TYPE_NONE:
		mausb_release_event_resources(dev, event);
		break;
	case MAUSB_EVENT_TYPE_MGMT_REQUEST_TIMED_OUT:
		mausb_complete_timeout_event(dev, event);
		break;
	default:
		break;
	}

	mausb_notify_completed_user_events(dev->ring_buffer);
}

static void mausb_hpal_kernel_work(struct work_struct *work)
{
	struct mausb_device *dev = container_of(work, struct mausb_device,
						work);
	struct mausb_event *event;
	struct mausb_event local_event;
	int status;
	u16 i;
	u16 events;
	u16 completed_events;
	unsigned long flags;
	struct mausb_ring_buffer *dev_mausb_ring = dev->ring_buffer;

	spin_lock_irqsave(&dev->num_of_user_events_lock, flags);
	events = dev->num_of_user_events;
	completed_events = dev->num_of_completed_events;
	dev->num_of_user_events = 0;
	dev->num_of_completed_events = 0;
	spin_unlock_irqrestore(&dev->num_of_user_events_lock, flags);

	status = mausb_ring_buffer_move_tail(dev_mausb_ring, completed_events);
	if (status < 0) {
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Dequeue failed, status=%d", status);
		queue_work(dev->workq, &dev->socket_disconnect_work);
		queue_work(dev->workq, &dev->hcd_disconnect_work);
		return;
	}

	for (i = 0; i < events; ++i) {
		event = mausb_ring_current_from_user(dev_mausb_ring);
		memcpy(&local_event, event, sizeof(local_event));
		/* Prevent reloading fields from the user-writable ring slot. */
		barrier();
		mausb_ring_next_from_user(dev_mausb_ring);
		mausb_process_event(dev, &local_event);
	}
}

static bool mausb_destroy_channels(struct mausb_device *dev)
{
	struct mausb_ip_ctx *mgmt_channel;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&mhcd->lock, flags);
	dev->disconnecting = true;
	spin_unlock_irqrestore(&mhcd->lock, flags);

	mutex_lock(&dev->channel_lock);

	/* Pair with smp_store_release() in mausb_init_ip_ctx(). */
	mgmt_channel = smp_load_acquire(&dev->mgmt_channel);

	/*
	 * Destroy in connect-callback spawn order (mgmt -> ctrl -> bulk ->
	 * isoch) so a completing parent connect callback cannot create a child
	 * channel after teardown has already passed it.
	 */
	mausb_destroy_ip_ctx(mgmt_channel);
	WRITE_ONCE(dev->mgmt_channel, NULL);

	mausb_destroy_ip_ctx(dev->ctrl_channel);
	dev->ctrl_channel = NULL;

	mausb_destroy_ip_ctx(dev->bulk_channel);
	dev->bulk_channel = NULL;

	mausb_destroy_ip_ctx(dev->isoch_channel);
	dev->isoch_channel = NULL;

	for (i = 0; i < MAUSB_CHANNEL_MAP_LENGTH; ++i)
		mausb_set_data_channel(dev, i, NULL);

	mutex_unlock(&dev->channel_lock);

	return mgmt_channel != NULL;
}

static void mausb_socket_disconnect_event(struct work_struct *work)
{
	struct mausb_device *dev = container_of(work, struct mausb_device,
						socket_disconnect_work);
	struct mausb_event event;
	int status;

	dev_info(mausb_host_dev.this_device, "Disconnect madev_addr=%d",
		 dev->madev_addr);

	if (mausb_destroy_channels(dev)) {
		if (dev->ring_buffer) {
			memset(&event, 0, sizeof(event));
			event.type = MAUSB_EVENT_TYPE_NETWORK_DISCONNECTED;
			event.data.device_id = dev->id;

			status = mausb_enqueue_event_to_user(dev, &event);

			dev_info(mausb_host_dev.this_device, "Network disconnected notification sent status=%d",
				 status);
		}

		dev_info(mausb_host_dev.this_device, "Releasing MAUSB device ref");
		kref_put(&dev->refcount, mausb_release_ma_dev_async);
	}
}

static void mausb_disconnect_ma_dev(struct mausb_device *dev)
{
	unsigned long flags;
	bool no_usb_devs;

	dev_info(mausb_host_dev.this_device, "Disconnecting MAUSB device madev_addr=%d",
		 dev->madev_addr);

	spin_lock_irqsave(&mhcd->lock, flags);
	dev->disconnecting = true;
	no_usb_devs = atomic_read(&dev->num_of_usb_devices) == 0;
	spin_unlock_irqrestore(&mhcd->lock, flags);

	if (!dev->dev_connected) {
		dev_warn(mausb_host_dev.this_device, "MAUSB device is not connected");
		if (READ_ONCE(dev->mgmt_channel))
			queue_work(dev->workq, &dev->socket_disconnect_work);
		return;
	}

	mausb_hcd_disconnect(dev->port_number, dev->dev_type, dev->dev_speed);

	if (dev->dev_type == USB30HUB)
		mausb_hcd_disconnect(dev->port_number, USB20HUB, HIGH_SPEED);

	if (no_usb_devs && READ_ONCE(dev->mgmt_channel))
		queue_work(dev->workq, &dev->socket_disconnect_work);
}

static void mausb_hcd_disconnect_event(struct work_struct *work)
{
	struct mausb_device *ma_dev = container_of(work, struct mausb_device,
						   hcd_disconnect_work);

	mausb_disconnect_ma_dev(ma_dev);
}

static void mausb_delete_madev(struct work_struct *work)
{
	struct mausb_device *dev = container_of(work, struct mausb_device,
						madev_delete_work);
	struct mausb_event	event;
	struct completion	completion;
	struct completion	*user_event;
	struct mausb_completion mausb_completion;
	long status;
	unsigned long timeout = msecs_to_jiffies(MAUSB_DELETE_MADEV_TIMEOUT_MS);

	dev_info(mausb_host_dev.this_device, "Deleting MAUSB device madev_addr=%d",
		 dev->madev_addr);

	timer_shutdown_sync(&dev->connection_timer);

	/* Client IS responsive */
	if (dev->ring_buffer && !atomic_read(&dev->unresponsive_client)) {
		memset(&event, 0, sizeof(event));
		event.type = MAUSB_EVENT_TYPE_DELETE_MA_DEV;
		event.mgmt.delete_ma_dev.device_id = dev->id;
		event.mgmt.delete_ma_dev.event_id  = mausb_event_id(dev);

		init_completion(&completion);
		mausb_completion.completion_event = &completion;
		mausb_completion.event_id = event.mgmt.delete_ma_dev.event_id;
		mausb_completion.mausb_event = &event;

		mausb_insert_event(dev, &mausb_completion);

		status = mausb_enqueue_event_to_user(dev, &event);
		if (status < 0) {
			mausb_remove_event(dev, &mausb_completion);
			dev_err(mausb_host_dev.this_device, "Ring buffer full, enqueue failed");
			goto teardown;
		}
		dev_dbg(mausb_host_dev.this_device, "Deleting MAUSB device...");

		status = wait_for_completion_interruptible_timeout(&completion,
								   timeout);

		dev_dbg(mausb_host_dev.this_device, "Deleting MAUSB device event finished with %ld",
			status);

		mausb_remove_event(dev, &mausb_completion);

		user_event = &dev->user_finished_event;

		status = wait_for_completion_interruptible_timeout(user_event,
								   timeout);
		dev_info(mausb_host_dev.this_device, "User event finished with %ld",
			 status);
	}

teardown:
	mausb_remove_madev_from_list(dev->madev_addr);
	flush_workqueue(dev->workq);
	mausb_destroy_channels(dev);
	destroy_workqueue(dev->workq);

	mausb_clear_hcd_madev(dev->port_number, dev);

	if (dev->ring_buffer) {
		mausb_ring_buffer_cleanup(dev);
		mausb_put_ring_buffer(dev->ring_buffer);
		dev->ring_buffer = NULL;
	}

	mausb_complete_urbs_from_tree(dev);
	mausb_destroy_recv_buf_xa(dev);

	put_net(dev->net_ns);

	kfree(dev);
	mausb_signal_empty_mss();

	dev_dbg(mausb_host_dev.this_device, "MAUSB device deleted.");
}

static void mausb_ping_work(struct work_struct *work)
{
	struct mausb_device *dev = container_of(work, struct mausb_device,
						ping_work);

	if (mausb_start_connection_timer(dev) < 0) {
		dev_err(mausb_host_dev.this_device, "Session timeout - disconnnecting device madev_addr=%d",
			dev->madev_addr);
		queue_work(dev->workq, &dev->socket_disconnect_work);
		queue_work(dev->workq, &dev->hcd_disconnect_work);
		return;
	}

	mausb_ping_event_to_user(dev);
}

static void mausb_heartbeat_work(struct work_struct *work)
{
	struct mausb_device *dev = container_of(work, struct mausb_device,
						heartbeat_work);

	dev_err(mausb_host_dev.this_device, "App is unresponsive - disconnect device");
	atomic_set(&dev->unresponsive_client, 1);
	mausb_complete_urbs_from_tree(dev);
	queue_work(dev->workq, &dev->socket_disconnect_work);
	queue_work(dev->workq, &dev->hcd_disconnect_work);
}

static void mausb_connection_timer_func(struct timer_list *timer)
{
	struct mausb_device *dev = container_of(timer, struct mausb_device,
						connection_timer);

	queue_work(dev->workq, &dev->ping_work);
}

static void mausb_heartbeat_timer_func(struct timer_list *timer)
{
	unsigned long flags;
	struct mausb_device *dev = NULL;

	if (mausb_start_heartbeat_timer() < 0) {
		dev_err(mausb_host_dev.this_device, "App is unresponsive - disconnecting devices");
		spin_lock_irqsave(&mss.lock, flags);

		/* Reset connected clients */
		mss.client_connected = false;
		mss.missed_heartbeats = 0;

		list_for_each_entry(dev, &mss.madev_list, list_entry) {
			dev_vdbg(mausb_host_dev.this_device, "Enqueue heartbeat_work madev_addr=%x",
				 dev->madev_addr);
			queue_work(dev->workq, &dev->heartbeat_work);
		}

		complete(&mss.client_stopped);
		spin_unlock_irqrestore(&mss.lock, flags);
	}
}

static int mausb_create_madev(struct mausb_device_address dev_addr,
			      u8 madev_address)
{
	struct mausb_device *dev;
	unsigned long flags;
	char workq_name[16];
	struct workqueue_struct *workq;
	int error;

	memset(workq_name, 0, sizeof(workq_name));
	sprintf(workq_name, "%x", madev_address);
	strcat(workq_name, "_madev_workq");

	dev_vdbg(mausb_host_dev.this_device, "madev_workq_name = %s",
		 workq_name);

	workq = alloc_ordered_workqueue(workq_name, WQ_MEM_RECLAIM);
	if (!workq)
		return -ENOMEM;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev) {
		dev_alert(mausb_host_dev.this_device, "Could not allocate MAUSB device!");
		error = -ENOMEM;
		goto err_workq;
	}

	dev_dbg(mausb_host_dev.this_device, "Create MAUSB device.");

	dev->workq = workq;

	INIT_WORK(&dev->work, mausb_hpal_kernel_work);
	INIT_WORK(&dev->socket_disconnect_work, mausb_socket_disconnect_event);
	INIT_WORK(&dev->hcd_disconnect_work, mausb_hcd_disconnect_event);
	INIT_WORK(&dev->madev_delete_work, mausb_delete_madev);
	INIT_WORK(&dev->ping_work, mausb_ping_work);
	INIT_WORK(&dev->heartbeat_work, mausb_heartbeat_work);

	kref_init(&dev->refcount);

	dev->event_id = 0;
	spin_lock_init(&dev->event_id_lock);

	INIT_LIST_HEAD(&dev->completion_events);
	spin_lock_init(&dev->completion_events_lock);
	xa_init_flags(&dev->recv_buf_xa, XA_FLAGS_ALLOC1);
	dev->recv_buf_next_id = 1;
	spin_lock_init(&dev->num_of_user_events_lock);
	spin_lock_init(&dev->connection_timer_lock);
	mutex_init(&dev->channel_lock);

	init_completion(&dev->user_finished_event);
	atomic_set(&dev->unresponsive_client, 0);

	timer_setup(&dev->connection_timer, mausb_connection_timer_func, 0);

	dev->dev_addr = dev_addr;
	dev->madev_addr = madev_address;
	dev->net_ns = get_net(current->nsproxy->net_ns);

	error = mausb_init_ip_ctx(&dev->mgmt_channel, dev->net_ns,
				  dev->dev_addr.ip.address,
				  dev->dev_addr.ip.port.management, dev,
				  mausb_ip_callback, MAUSB_MGMT_CHANNEL);
	if (error) {
		dev_err(mausb_host_dev.this_device, "Mgmt ip context init failed: error=%d",
			error);
		goto err_ip_ctx;
	}

	spin_lock_irqsave(&mss.lock, flags);

	if (mss.deinit_in_progress) {
		spin_unlock_irqrestore(&mss.lock, flags);
		dev_alert(mausb_host_dev.this_device, "Device creating failed - mss deinit in progress");
		error = -ESHUTDOWN;
		goto err_destroy_ip;
	}

	if (mausb_get_dev_from_addr_unsafe(madev_address)) {
		spin_unlock_irqrestore(&mss.lock, flags);
		dev_warn(mausb_host_dev.this_device, "MAUSB device already connected, madev_address=%x",
			 madev_address);
		error = -EEXIST;
		goto err_destroy_ip;
	}

	if (!list_empty(&mss.available_ring_buffers)) {
		dev->ring_buffer = container_of(mss.available_ring_buffers.next,
						struct mausb_ring_buffer,
						list_entry);
		list_del_init(&dev->ring_buffer->list_entry);
	} else {
		dev_alert(mausb_host_dev.this_device, "Ring buffer for mausb device is not available!");
	}

	list_add_tail(&dev->list_entry, &mss.madev_list);

	reinit_completion(&mss.empty);

	mausb_ip_connect_async(dev->mgmt_channel);

	spin_unlock_irqrestore(&mss.lock, flags);

	return 0;

err_destroy_ip:
	mausb_destroy_ip_ctx(dev->mgmt_channel);
err_ip_ctx:
	put_net(dev->net_ns);
	kfree(dev);
err_workq:
	destroy_workqueue(workq);
	return error;
}

void mausb_release_ma_dev_async(struct kref *kref)
{
	struct mausb_device *dev = container_of(kref, struct mausb_device,
						refcount);

	dev_info(mausb_host_dev.this_device, "Scheduling work for MAUSB device to be deleted");

	queue_work(mss.delete_workq, &dev->madev_delete_work);
}

int mausb_initiate_dev_connection(struct mausb_device_address dev_addr,
				  u8 madev_address)
{
	int error;
	struct mausb_device *dev;
	unsigned long flags;

	spin_lock_irqsave(&mss.lock, flags);
	dev = mausb_get_dev_from_addr_unsafe(madev_address);
	spin_unlock_irqrestore(&mss.lock, flags);

	if (dev) {
		dev_warn(mausb_host_dev.this_device, "MAUSB device already connected, madev_address=%x",
			 madev_address);
		return -EEXIST;
	}

	error = mausb_create_madev(dev_addr, madev_address);
	if (error)
		return error;

	dev_info(mausb_host_dev.this_device, "New MAUSB device created madev_addr=%d",
		 madev_address);

	return 0;
}

void mausb_on_madev_connected(struct mausb_device *dev)
{
	struct mausb_event mausb_event;

	mausb_dev_reset_req_event(&mausb_event);
	mausb_enqueue_event_to_user(dev, &mausb_event);
}

int mausb_enqueue_event_from_user(u8 madev_addr, u16 num_of_events,
				  u16 num_of_completed)
{
	unsigned long flags;
	struct mausb_device *dev;

	spin_lock_irqsave(&mss.lock, flags);
	dev = mausb_get_dev_from_addr_unsafe(madev_addr);

	if (!dev) {
		spin_unlock_irqrestore(&mss.lock, flags);
		return -EINVAL;
	}

	spin_lock(&dev->num_of_user_events_lock);
	dev->num_of_user_events += num_of_events;
	dev->num_of_completed_events += num_of_completed;
	spin_unlock(&dev->num_of_user_events_lock);
	queue_work(dev->workq, &dev->work);
	spin_unlock_irqrestore(&mss.lock, flags);

	return 0;
}

int mausb_enqueue_event_to_user(struct mausb_device *dev,
				struct mausb_event *event)
{
	int status;

	event->madev_addr = dev->madev_addr;
	status = mausb_ring_buffer_put(dev->ring_buffer, event);
	if (status < 0) {
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Ring buffer operation failed");
		/*
		 * Only received data events carry a buffer owned by this path;
		 * URB-bearing events are unwound by their callers.
		 */
		if (event->type == MAUSB_EVENT_TYPE_RECEIVED_DATA_MSG)
			mausb_release_event_resources(dev, event);
		return status;
	}

	mausb_notify_ring_events(dev->ring_buffer);
	dev_vdbg(mausb_host_dev.this_device, "User-space notification sent.");

	return 0;
}

int mausb_data_req_enqueue_event(struct mausb_device *dev, u16 ep_handle,
				 struct urb *request)
{
	int status = 0;
	unsigned long flags;
	struct mausb_event mausb_event;
	struct mausb_urb_ctx *urb_ctx;

	urb_ctx = mausb_create_urb_ctx(dev, request, &status);
	if (!urb_ctx)
		return status;

	mausb_init_data_iterator(&urb_ctx->iterator, request->transfer_buffer,
				 request->transfer_buffer_length, request->sg,
				 request->num_sgs > 0 ?
					(unsigned int)request->num_sgs : 0);

	memset(&mausb_event, 0, sizeof(mausb_event));
	mausb_event.madev_addr = dev->madev_addr;
	mausb_event.type   = MAUSB_EVENT_TYPE_SEND_DATA_MSG;
	mausb_event.status = 0;

	mausb_event.data.transfer_type =
		mausb_transfer_type_from_usb(&request->ep->desc);
	mausb_event.data.device_id	= dev->id;
	mausb_event.data.ep_handle	= ep_handle;
	mausb_event.data.urb		= (uintptr_t)request;
	mausb_event.data.setup_packet	=
		(usb_endpoint_xfer_control(&request->ep->desc) &&
			request->setup_packet);
	mausb_event.data.transfer_size	= request->transfer_buffer_length;
	mausb_event.data.direction	= (usb_urb_dir_in(request) ?
						MAUSB_DATA_MSG_DIRECTION_IN :
						MAUSB_DATA_MSG_DIRECTION_OUT);
	mausb_event.data.transfer_size +=
		((mausb_event.data.direction == MAUSB_DATA_MSG_DIRECTION_OUT &&
			mausb_event.data.setup_packet) ?
				MAUSB_CONTROL_SETUP_SIZE : 0);
	mausb_event.data.rem_transfer_size = mausb_event.data.transfer_size;
	mausb_event.data.transfer_flags	   = request->transfer_flags;
	mausb_event.data.transfer_eot	   = false;
	mausb_event.data.isoch_seg_num	   = (u32)request->number_of_packets;
	mausb_event.data.recv_buf	   = 0;
	mausb_event.data.payload_size	   =
		(usb_endpoint_xfer_isoc(&request->ep->desc) &&
		 usb_endpoint_dir_out(&request->ep->desc)) ?
		(request->iso_frame_desc[request->number_of_packets - 1]
								.offset +
		 request->iso_frame_desc[request->number_of_packets - 1]
								.length) : 0;

	if (mausb_event.data.setup_packet) {
		memcpy(mausb_event.data.hdr_ack, request->setup_packet,
		       MAUSB_CONTROL_SETUP_SIZE);
		memcpy(shift_ptr(mausb_event.data.hdr_ack,
				 MAUSB_CONTROL_SETUP_SIZE),
		       &request->dev->route, sizeof(request->dev->route));
	}

	/*
	 * Hold mhcd->lock across usb_hcd_link_urb_to_ep(), tree insertion,
	 * ring insertion, and use_count increment so a concurrent dequeue or
	 * completion cannot give back or free the URB before enqueue commits.
	 */
	spin_lock_irqsave(&mhcd->lock, flags);

	if (atomic_read(&dev->unresponsive_client)) {
		dev_err_ratelimited(&request->dev->dev,
				    "Client is not responsive anymore - finish urb immediately");
		status = -EHOSTDOWN;
		goto err_unlock;
	}

	status = usb_hcd_link_urb_to_ep(request->hcpriv, request);
	if (status) {
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Error %d while linking urb to hcd_endpoint",
				    status);
		goto err_unlock;
	}

	if (mausb_insert_urb_ctx_in_tree(urb_ctx)) {
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Urb_ctx insertion failed");
		status = -EEXIST;
		goto err_unlink;
	}

	status = mausb_ring_buffer_put(dev->ring_buffer, &mausb_event);
	if (status < 0) {
		dev_err_ratelimited(&request->dev->dev,
				    "Failed to enqueue event to user-space ep_handle=%#x, status=%d",
				    mausb_event.data.ep_handle, status);
		goto err_delete;
	}

	atomic_inc(&request->use_count);
	spin_unlock_irqrestore(&mhcd->lock, flags);

	mausb_notify_ring_events(dev->ring_buffer);
	dev_vdbg(mausb_host_dev.this_device, "User-space notification sent.");

	return 0;

err_delete:
	mausb_delete_urb_ctx_from_tree(urb_ctx);
err_unlink:
	usb_hcd_unlink_urb_from_ep(request->hcpriv, request);
err_unlock:
	spin_unlock_irqrestore(&mhcd->lock, flags);
	mausb_put_urb_ctx(urb_ctx);
	return status;
}

void mausb_complete_request(struct mausb_device *dev, struct urb *urb,
			    u32 actual_length, int status)
{
	mausb_hcd_urb_complete(dev, urb, actual_length, status);
}

int mausb_signal_event(struct mausb_device *dev,
		       struct mausb_event *event, u64 event_id)
{
	unsigned long flags;
	struct mausb_completion *mausb_completion;

	spin_lock_irqsave(&dev->completion_events_lock, flags);
	list_for_each_entry(mausb_completion, &dev->completion_events,
			    list_entry) {
		if (mausb_completion->event_id == event_id) {
			memcpy(mausb_completion->mausb_event, event,
			       sizeof(*event));
			complete(mausb_completion->completion_event);
			spin_unlock_irqrestore(&dev->completion_events_lock,
					       flags);
			return 0;
		}
	}
	spin_unlock_irqrestore(&dev->completion_events_lock, flags);

	return -ETIMEDOUT;
}

static int mausb_start_connection_timer(struct mausb_device *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->connection_timer_lock, flags);

	if (++dev->receive_failures_num > MAUSB_MAX_RECEIVE_FAILURES) {
		dev_err(mausb_host_dev.this_device, "Missed more than %d ping responses",
			MAUSB_MAX_RECEIVE_FAILURES);
		spin_unlock_irqrestore(&dev->connection_timer_lock, flags);
		return -ETIMEDOUT;
	}

	mod_timer(&dev->connection_timer, jiffies + msecs_to_jiffies(1000));

	spin_unlock_irqrestore(&dev->connection_timer_lock, flags);

	return 0;
}

void mausb_reset_connection_timer(struct mausb_device *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->connection_timer_lock, flags);
	dev->receive_failures_num = 0;

	mod_timer(&dev->connection_timer, jiffies + msecs_to_jiffies(1000));

	spin_unlock_irqrestore(&dev->connection_timer_lock, flags);
}

static int mausb_start_heartbeat_timer(void)
{
	unsigned long flags;

	spin_lock_irqsave(&mss.lock, flags);
	if (++mss.missed_heartbeats > MAUSB_MAX_MISSED_HEARTBEATS) {
		dev_err(mausb_host_dev.this_device, "Missed more than %d heartbeats",
			MAUSB_MAX_MISSED_HEARTBEATS);
		spin_unlock_irqrestore(&mss.lock, flags);
		return -ETIMEDOUT;
	}

	spin_unlock_irqrestore(&mss.lock, flags);
	mod_timer(&mss.heartbeat_timer,
		  jiffies + msecs_to_jiffies(MAUSB_HEARTBEAT_TIMEOUT_MS));

	return 0;
}

void mausb_reset_heartbeat_cnt(void)
{
	unsigned long flags;

	spin_lock_irqsave(&mss.lock, flags);
	mss.missed_heartbeats = 0;
	spin_unlock_irqrestore(&mss.lock, flags);
}

static void mausb_execute_urb_dequeue(struct work_struct *dequeue_work)
{
	struct mausb_urb_ctx *urb_ctx =
			container_of(dequeue_work, struct mausb_urb_ctx, work);
	struct urb		  *urb = urb_ctx->urb;
	struct mausb_endpoint_ctx *ep_ctx;
	struct mausb_device	  *ma_dev;
	struct mausb_event	  mausb_event;
	u16 ep_handle;
	u16 dev_handle;
	int status = 0;

	ep_ctx = mausb_get_ep_ctx(urb->ep);
	if (!ep_ctx)
		goto complete_urb;

	ma_dev = ep_ctx->ma_dev;
	ep_handle = READ_ONCE(ep_ctx->ep_handle);
	dev_handle = ep_ctx->dev_handle;

	if (atomic_read(&ma_dev->unresponsive_client)) {
		dev_err(mausb_host_dev.this_device, "Client is not responsive anymore - finish urb immediately urb=%p, ep_handle=%#x, dev_handle=%#x",
			urb, ep_handle, dev_handle);
		goto complete_urb;
	}

	dev_vdbg(mausb_host_dev.this_device, "urb=%p, ep_handle=%#x, dev_handle=%#x",
		 urb, ep_handle, dev_handle);

	if (!usb_endpoint_xfer_isoc(&urb->ep->desc)) {
		status = mausb_canceltransfer_event_to_user(ma_dev, dev_handle,
							    ep_handle,
							    (uintptr_t)urb);
		if (status < 0)
			goto complete_urb;
	}

	memset(&mausb_event, 0, sizeof(mausb_event));

	mausb_event.type   = MAUSB_EVENT_TYPE_DELETE_DATA_TRANSFER;
	mausb_event.status = 0;

	mausb_event.data.transfer_type =
				mausb_transfer_type_from_usb(&urb->ep->desc);
	mausb_event.data.device_id     = ma_dev->id;
	mausb_event.data.ep_handle     = ep_handle;
	mausb_event.data.urb	       = (uintptr_t)urb;
	mausb_event.data.direction     = (usb_urb_dir_in(urb) ?
						MAUSB_DATA_MSG_DIRECTION_IN :
						MAUSB_DATA_MSG_DIRECTION_OUT);

	status = mausb_enqueue_event_to_user(ma_dev, &mausb_event);
	if (status < 0) {
		dev_alert(mausb_host_dev.this_device, "Failed to enqueue event to user-space ep_handle=%#x, status=%d",
			  mausb_event.data.ep_handle, status);
		goto complete_urb;
	}

	if (!mausb_return_urb_ctx_to_tree(urb_ctx, false)) {
		dev_alert(mausb_host_dev.this_device, "Failed to insert in tree urb=%p ep_handle=%#x, status=%d",
			  urb, mausb_event.data.ep_handle, status);
		goto complete_urb;
	}

	mausb_put_ep_ctx(ep_ctx);
	return;

complete_urb:
	mausb_put_ep_ctx(ep_ctx);
	mausb_complete_urb_ctx(urb_ctx, 0, -EPROTO);
}

int mausb_initialize_mss(void)
{
	mss.delete_workq = alloc_workqueue("mausb_delete_wq", 0, 0);
	if (!mss.delete_workq)
		return -ENOMEM;

	spin_lock_init(&mss.lock);
	INIT_LIST_HEAD(&mss.madev_list);
	INIT_LIST_HEAD(&mss.available_ring_buffers);

	init_completion(&mss.empty);
	complete(&mss.empty);
	init_completion(&mss.rings_events.mausb_ring_has_events);
	atomic_set(&mss.rings_events.mausb_stop_reading_ring_events, 0);
	mss.deinit_in_progress	= false;
	mss.ring_buffer_id	= 0;
	mss.client_connected = false;
	mss.missed_heartbeats = 0;
	init_completion(&mss.client_stopped);
	atomic_set(&mss.num_of_transitions_to_sleep, 0);

	timer_setup(&mss.heartbeat_timer, mausb_heartbeat_timer_func, 0);

	return 0;
}

void mausb_deinitialize_mss(void)
{
	struct mausb_device *dev = NULL;
	unsigned long flags;
	unsigned long timeout =
			msecs_to_jiffies(MAUSB_CLIENT_STOPPED_TIMEOUT_MS);
	bool client_connected;

	spin_lock_irqsave(&mss.lock, flags);

	mss.deinit_in_progress = true;
	client_connected = mss.client_connected;

	list_for_each_entry(dev, &mss.madev_list, list_entry) {
		dev_dbg(mausb_host_dev.this_device, "Enqueue mausb_hcd_disconnect_work madev_addr=%x",
			dev->madev_addr);
		queue_work(dev->workq, &dev->hcd_disconnect_work);
	}

	spin_unlock_irqrestore(&mss.lock, flags);

	wait_for_completion(&mss.empty);
	dev_dbg(mausb_host_dev.this_device, "Waiting for completion on disconnect_event ended");
	mausb_stop_ring_events();

	if (client_connected) {
		timeout = wait_for_completion_timeout(&mss.client_stopped,
						      timeout);
		if (timeout > 0)
			dev_dbg(mausb_host_dev.this_device, "Remaining time after waiting for stopping client %ld",
				timeout);
	}

	spin_lock_irqsave(&mss.lock, flags);
	mss.client_connected = false;
	spin_unlock_irqrestore(&mss.lock, flags);

	timer_shutdown_sync(&mss.heartbeat_timer);
	destroy_workqueue(mss.delete_workq);
	mss.delete_workq = NULL;
}

int mausb_register_power_state_listener(void)
{
	dev_dbg(mausb_host_dev.this_device, "Registering power states listener");

	mhcd->power_state_listener.notifier_call = mausb_power_state_cb;
	return register_pm_notifier(&mhcd->power_state_listener);
}

void mausb_unregister_power_state_listener(void)
{
	dev_dbg(mausb_host_dev.this_device, "Un-registering power states listener");

	unregister_pm_notifier(&mhcd->power_state_listener);
}

static int mausb_power_state_cb(struct notifier_block *nb, unsigned long action,
				void *data)
{
	unsigned long flags;
	struct mausb_device *dev = NULL;

	dev_info(mausb_host_dev.this_device, "Power state callback action = %ld",
		 action);
	if (action == PM_SUSPEND_PREPARE || action == PM_HIBERNATION_PREPARE) {
		/* Stop heartbeat timer */
		del_timer_sync(&mss.heartbeat_timer);
		dev_info(mausb_host_dev.this_device, "Saving state before sleep");
		spin_lock_irqsave(&mss.lock, flags);
		if (!list_empty(&mss.madev_list))
			atomic_inc(&mss.num_of_transitions_to_sleep);

		list_for_each_entry(dev, &mss.madev_list, list_entry) {
			dev_info(mausb_host_dev.this_device, "Enqueue heartbeat_work madev_addr=%x",
				 dev->madev_addr);
			queue_work(dev->workq, &dev->heartbeat_work);
		}

		spin_unlock_irqrestore(&mss.lock, flags);
	} else if (action == PM_POST_SUSPEND || action == PM_POST_HIBERNATION) {
		mausb_reset_heartbeat_cnt();
		/* Start hearbeat timer */
		mod_timer(&mss.heartbeat_timer, jiffies +
			  msecs_to_jiffies(MAUSB_HEARTBEAT_TIMEOUT_MS));
	}
	return NOTIFY_OK;
}

static void mausb_populate_standard_ep_descriptor(struct usb_ep_desc *std_desc,
						  struct usb_endpoint_descriptor
						  *usb_std_desc)
{
	std_desc->bLength	   = usb_std_desc->bLength;
	std_desc->bDescriptorType  = usb_std_desc->bDescriptorType;
	std_desc->bEndpointAddress = usb_std_desc->bEndpointAddress;
	std_desc->bmAttributes	   = usb_std_desc->bmAttributes;
	std_desc->wMaxPacketSize   = usb_std_desc->wMaxPacketSize;
	std_desc->bInterval	   = usb_std_desc->bInterval;
}

static void
mausb_populate_superspeed_ep_descriptor(struct usb_ss_ep_comp_desc *ss_desc,
					struct usb_ss_ep_comp_descriptor*
					usb_ss_desc)
{
	ss_desc->bLength	   = usb_ss_desc->bLength;
	ss_desc->bDescriptorType   = usb_ss_desc->bDescriptorType;
	ss_desc->bMaxBurst	   = usb_ss_desc->bMaxBurst;
	ss_desc->bmAttributes	   = usb_ss_desc->bmAttributes;
	ss_desc->wBytesPerInterval = usb_ss_desc->wBytesPerInterval;
}

void
mausb_init_standard_ep_descriptor(struct ma_usb_ephandlereq_desc_std *std_desc,
				  struct usb_endpoint_descriptor *usb_std_desc)
{
	mausb_populate_standard_ep_descriptor(&std_desc->usb20, usb_std_desc);
}

void
mausb_init_superspeed_ep_descriptor(struct ma_usb_ephandlereq_desc_ss *ss_desc,
				    struct usb_endpoint_descriptor *
				    usb_std_desc,
				    struct usb_ss_ep_comp_descriptor *
				    usb_ss_desc)
{
	mausb_populate_standard_ep_descriptor(&ss_desc->usb20, usb_std_desc);
	mausb_populate_superspeed_ep_descriptor(&ss_desc->usb31, usb_ss_desc);
}

struct mausb_device *mausb_get_dev_from_addr_unsafe(u8 madev_addr)
{
	struct mausb_device *dev = NULL;

	list_for_each_entry(dev, &mss.madev_list, list_entry) {
		if (dev->madev_addr == madev_addr)
			return dev;
	}

	return NULL;
}

static void mausb_remove_madev_from_list(u8 madev_addr)
{
	unsigned long flags;
	struct mausb_device *ma_dev = NULL;
	struct mausb_device *tmp = NULL;

	spin_lock_irqsave(&mss.lock, flags);

	list_for_each_entry_safe(ma_dev, tmp, &mss.madev_list, list_entry) {
		if (ma_dev->madev_addr == madev_addr) {
			list_del(&ma_dev->list_entry);
			break;
		}
	}

	if (list_empty(&mss.madev_list))
		reinit_completion(&mss.rings_events.mausb_ring_has_events);

	spin_unlock_irqrestore(&mss.lock, flags);
}

static void mausb_signal_empty_mss(void)
{
	unsigned long flags;

	spin_lock_irqsave(&mss.lock, flags);
	if (list_empty(&mss.madev_list))
		complete(&mss.empty);
	spin_unlock_irqrestore(&mss.lock, flags);
}

static inline
struct mausb_ip_ctx *mausb_get_data_channel(struct mausb_device *ma_dev,
					    enum mausb_channel channel)
{
	if (channel >= MAUSB_CHANNEL_MAP_LENGTH)
		return NULL;

	/* Pair with smp_store_release() in mausb_set_data_channel(). */
	return smp_load_acquire(&ma_dev->channel_map[channel]);
}

static void mausb_set_data_channel(struct mausb_device *ma_dev,
				   enum mausb_channel channel,
				   struct mausb_ip_ctx *ip_ctx)
{
	if (channel >= MAUSB_CHANNEL_MAP_LENGTH)
		return;

	/* Pair with smp_load_acquire() in mausb_get_data_channel(). */
	smp_store_release(&ma_dev->channel_map[channel], ip_ctx);
}

int mausb_send_data(struct mausb_device *dev, enum mausb_channel channel_num,
		    struct mausb_kvec_data_wrapper *data)
{
	struct mausb_ip_ctx *channel = mausb_get_data_channel(dev, channel_num);
	int status = 0;

	if (!channel)
		return -ECHRNG;

	status = mausb_ip_send(channel, data);
	if (status < 0) {
		dev_err(mausb_host_dev.this_device, "Send failed. Disconnecting... status=%d",
			status);
		queue_work(dev->workq, &dev->socket_disconnect_work);
		queue_work(dev->workq, &dev->hcd_disconnect_work);
	}

	return status;
}

int mausb_send_transfer_ack(struct mausb_device *dev, struct mausb_event *event)
{
	char ack_buf[sizeof(event->data.hdr_ack)] __aligned(4);
	struct ma_usb_hdr_common *ack_hdr;
	struct kvec kvec;
	struct mausb_kvec_data_wrapper data_to_send;
	enum mausb_channel channel;

	memcpy(ack_buf, event->data.hdr_ack, sizeof(ack_buf));
	ack_hdr = (struct ma_usb_hdr_common *)ack_buf;
	if (ack_hdr->length == 0)
		return 0;
	if (ack_hdr->length < sizeof(*ack_hdr) ||
	    ack_hdr->length > sizeof(ack_buf)) {
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Invalid transfer ack length: %u",
				    ack_hdr->length);
		return -EINVAL;
	}

	data_to_send.kvec	    = &kvec;
	data_to_send.kvec->iov_base = ack_buf;
	data_to_send.kvec->iov_len  = ack_hdr->length;
	data_to_send.kvec_num	    = 1;
	data_to_send.length	    = ack_hdr->length;

	channel = mausb_transfer_type_to_channel(event->data.transfer_type);
	return mausb_send_data(dev, channel, &data_to_send);
}

int mausb_send_data_msg(struct mausb_device *dev, struct mausb_event *event)
{
	struct mausb_urb_ctx *urb_ctx;
	int status = 0;

	if (event->status != 0) {
		dev_err(mausb_host_dev.this_device, "Event %d failed with status %d",
			event->type, event->status);
		mausb_complete_urb(dev, event);
		return event->status;
	}

	urb_ctx = mausb_get_urb_ctx(dev, (struct urb *)event->data.urb);

	if (!urb_ctx) {
		/* Transfer will be deleted from dequeue task */
		dev_warn(mausb_host_dev.this_device, "Urb is already cancelled for event=%d",
			 event->type);
		return status;
	}

	if (mausb_isoch_data_event(event)) {
		if (event->data.direction == MAUSB_DATA_MSG_DIRECTION_IN)
			status = mausb_send_isoch_in_msg(dev, event, urb_ctx);
		else
			status = mausb_send_isoch_out_msg(dev, event, urb_ctx);
	} else {
		if (event->data.direction == MAUSB_DATA_MSG_DIRECTION_IN)
			status = mausb_send_in_data_msg(dev, event, urb_ctx);
		else
			status = mausb_send_out_data_msg(dev, event, urb_ctx);
	}

	mausb_put_urb_ctx(urb_ctx);
	return status;
}

int mausb_receive_data_msg(struct mausb_device *dev, struct mausb_event *event)
{
	int status = 0;
	struct mausb_urb_ctx *urb_ctx = NULL;
	struct ma_usb_hdr_common *recv_buf;

	dev_vdbg(mausb_host_dev.this_device, "Direction=%d",
		 event->data.direction);

	recv_buf = mausb_take_recv_buf(dev, event->data.recv_buf);

	if (!mausb_isoch_data_event(event)) {
		status = mausb_send_transfer_ack(dev, event);
		if (status < 0) {
			dev_warn_ratelimited(mausb_host_dev.this_device,
					     "Sending acknowledgment failed");
			goto cleanup;
		}
	}

	urb_ctx = mausb_get_urb_ctx(dev, (struct urb *)event->data.urb);
	if (!urb_ctx) {
		/* Transfer will be deleted from dequeue task */
		dev_warn(mausb_host_dev.this_device, "Urb is already cancelled");
		goto cleanup;
	}

	if (mausb_isoch_data_event(event)) {
		if (event->data.direction == MAUSB_DATA_MSG_DIRECTION_IN)
			mausb_receive_isoch_in_data(dev, event, urb_ctx,
						    recv_buf);
		else
			mausb_receive_isoch_out(event, urb_ctx);
	} else {
		if (event->data.direction == MAUSB_DATA_MSG_DIRECTION_IN)
			mausb_receive_in_data(event, urb_ctx, recv_buf);
		else
			mausb_receive_out_data(event, urb_ctx);
	}

cleanup:
	mausb_put_urb_ctx(urb_ctx);
	kfree(recv_buf);
	return status;
}

int mausb_add_data_chunk(void *buffer, u32 buffer_size,
			 struct list_head *chunks_list)
{
	struct mausb_payload_chunk *data_chunk;

	data_chunk = kzalloc(sizeof(*data_chunk), GFP_KERNEL);
	if (!data_chunk)
		return -ENOMEM;

	/* Initialize data chunk for MAUSB header and add it to chunks list */
	INIT_LIST_HEAD(&data_chunk->list_entry);

	data_chunk->kvec.iov_base = buffer;
	data_chunk->kvec.iov_len  = buffer_size;
	list_add_tail(&data_chunk->list_entry, chunks_list);
	return 0;
}

int mausb_init_data_wrapper(struct mausb_kvec_data_wrapper *data,
			    struct list_head *chunks_list,
			    u32 num_of_data_chunks)
{
	struct mausb_payload_chunk *data_chunk = NULL;
	struct mausb_payload_chunk *tmp = NULL;
	u32 current_kvec = 0;

	data->length = 0;
	data->kvec = kcalloc(num_of_data_chunks, sizeof(struct kvec),
			     GFP_KERNEL);
	if (!data->kvec)
		return -ENOMEM;

	list_for_each_entry_safe(data_chunk, tmp, chunks_list, list_entry) {
		data->kvec[current_kvec].iov_base =
			data_chunk->kvec.iov_base;
		data->kvec[current_kvec].iov_len =
		    data_chunk->kvec.iov_len;
		++data->kvec_num;
		data->length += data_chunk->kvec.iov_len;
		++current_kvec;
	}
	return 0;
}

void mausb_cleanup_chunks_list(struct list_head *chunks_list)
{
	struct mausb_payload_chunk *data_chunk = NULL;
	struct mausb_payload_chunk *tmp = NULL;

	list_for_each_entry_safe(data_chunk, tmp, chunks_list, list_entry) {
		list_del(&data_chunk->list_entry);
		kfree(data_chunk);
	}
}

static void mausb_init_ip_ctx_helper(struct mausb_device *dev,
				     struct mausb_ip_ctx **ip_ctx,
				     u16 port,
				     enum mausb_channel channel)
{
	int status = mausb_init_ip_ctx(ip_ctx, dev->net_ns,
				       dev->dev_addr.ip.address, port, dev,
				       mausb_ip_callback, channel);
	if (status < 0) {
		dev_err(mausb_host_dev.this_device, "Init ip context failed with error=%d",
			status);
		queue_work(dev->workq, &dev->socket_disconnect_work);
		return;
	}

	mausb_ip_connect_async(*ip_ctx);
}

static void mausb_connect_callback(struct mausb_device *dev,
				   enum mausb_channel channel, int status)
{
	struct mausb_device_address *dev_addr = &dev->dev_addr;
	struct mausb_ip_ctx *fallback;

	dev_info(mausb_host_dev.this_device, "Connect callback for channel=%d with status=%d",
		      channel, status);

	if (status < 0) {
		queue_work(dev->workq, &dev->socket_disconnect_work);
		return;
	}

	if (channel == MAUSB_MGMT_CHANNEL) {
		if (dev_addr->ip.port.control == 0) {
			mausb_set_data_channel(dev, MAUSB_CTRL_CHANNEL,
					       dev->mgmt_channel);
			channel = MAUSB_CTRL_CHANNEL;
		} else {
			mausb_init_ip_ctx_helper(dev, &dev->ctrl_channel,
						 dev_addr->ip.port.control,
						 MAUSB_CTRL_CHANNEL);
			return;
		}
	}

	if (channel == MAUSB_CTRL_CHANNEL) {
		if (dev_addr->ip.port.control != 0)
			mausb_set_data_channel(dev, MAUSB_CTRL_CHANNEL,
					       dev->ctrl_channel);

		if (dev_addr->ip.port.bulk == 0) {
			fallback = mausb_get_data_channel(dev,
							  MAUSB_CTRL_CHANNEL);
			mausb_set_data_channel(dev, MAUSB_BULK_CHANNEL,
					       fallback);
			channel = MAUSB_BULK_CHANNEL;
		} else {
			mausb_init_ip_ctx_helper(dev, &dev->bulk_channel,
						 dev_addr->ip.port.bulk,
						 MAUSB_BULK_CHANNEL);
			return;
		}
	}

	if (channel == MAUSB_BULK_CHANNEL) {
		if (dev_addr->ip.port.bulk != 0)
			mausb_set_data_channel(dev, MAUSB_BULK_CHANNEL,
					       dev->bulk_channel);

		if (dev_addr->ip.port.isochronous == 0) {
			/* if there is no isoch port use tcp for it */
			fallback = mausb_get_data_channel(dev,
							  MAUSB_BULK_CHANNEL);
			mausb_set_data_channel(dev, MAUSB_ISOCH_CHANNEL,
					       fallback);
			channel = MAUSB_ISOCH_CHANNEL;
		} else {
			mausb_init_ip_ctx_helper(dev, &dev->isoch_channel,
						 dev_addr->ip.port.isochronous,
						 MAUSB_ISOCH_CHANNEL);
			return;
		}
	}

	if (channel == MAUSB_ISOCH_CHANNEL) {
		if (dev_addr->ip.port.isochronous != 0)
			mausb_set_data_channel(dev, MAUSB_ISOCH_CHANNEL,
					       dev->isoch_channel);

		fallback = mausb_get_data_channel(dev, MAUSB_CTRL_CHANNEL);
		mausb_set_data_channel(dev, MAUSB_INTR_CHANNEL, fallback);
		mausb_on_madev_connected(dev);
	}
}

static void mausb_handle_connect_event(struct mausb_device *dev,
				       enum mausb_channel channel, int status,
				       void *data)
{
	mausb_connect_callback(dev, channel, status);
}

static void mausb_handle_receive_event(struct mausb_device *dev,
				       enum mausb_channel channel, int status,
				       void *data)
{
	struct mausb_event event;

	memset(&event, 0, sizeof(event));
	event.madev_addr = dev->madev_addr;

	if (status <= 0) {
		dev_err(mausb_host_dev.this_device, "Receive event error status=%d",
			status);
		queue_work(dev->workq, &dev->socket_disconnect_work);
		queue_work(dev->workq, &dev->hcd_disconnect_work);
		return;
	}

	mausb_reset_connection_timer(dev);

	status = mausb_msg_received_event(dev, &event,
					  (struct ma_usb_hdr_common *)data,
					  channel);
	if (status == 0)
		status = mausb_enqueue_event_to_user(dev, &event);

	if (status < 0)
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Failed to enqueue, status=%d", status);
}

void mausb_ip_callback(void *ctx, enum mausb_channel channel,
		       enum mausb_link_action action, int status, void *data)
{
	struct mausb_device *dev = (struct mausb_device *)ctx;

	switch (action) {
	case MAUSB_LINK_CONNECT:
		mausb_handle_connect_event(dev, channel, status, data);
		break;
	case MAUSB_LINK_SEND:
		/*
		 * Currently there is nothing to do, as send operation is
		 * synchronous
		 */
		break;
	case MAUSB_LINK_RECV:
		mausb_handle_receive_event(dev, channel, status, data);
		break;
	case MAUSB_LINK_DISCONNECT:
		/*
		 * Currently there is nothing to do, as disconnect operation is
		 * synchronous
		 */
		break;
	default:
		dev_warn(mausb_host_dev.this_device, "Unknown network action");
	}
}

static int mausb_read_virtual_buffer(struct mausb_data_iter *iterator,
				     u32 byte_num,
				     struct list_head *data_chunks_list,
				     u32 *data_chunks_num)
{
	u32 rem_data		= 0;
	u32 bytes_to_read	= 0;
	struct mausb_payload_chunk *data_chunk = NULL;

	(*data_chunks_num) = 0;

	if (!data_chunks_list)
		return -EINVAL;

	INIT_LIST_HEAD(data_chunks_list);
	rem_data      = iterator->length - iterator->offset;
	bytes_to_read = min(byte_num, rem_data);

	if (bytes_to_read == 0)
		return 0;

	data_chunk = kzalloc(sizeof(*data_chunk), GFP_KERNEL);

	if (!data_chunk)
		return -ENOMEM;

	++(*data_chunks_num);

	data_chunk->kvec.iov_base = (u8 *)(iterator->buffer) + iterator->offset;
	data_chunk->kvec.iov_len = bytes_to_read;
	iterator->offset += bytes_to_read;

	list_add_tail(&data_chunk->list_entry, data_chunks_list);

	return 0;
}

static int mausb_read_scatterlist_buffer(struct mausb_data_iter *iterator,
					 u32 byte_num,
					 struct list_head *data_chunks_list,
					 u32 *data_chunks_num)
{
	u32 rem_data;
	u32 bytes_to_read;
	u32 skip;
	u32 orig_offset;
	struct scatterlist *sg;
	unsigned int i;

	*data_chunks_num = 0;

	if (!data_chunks_list)
		return -EINVAL;

	INIT_LIST_HEAD(data_chunks_list);
	rem_data = iterator->length - iterator->offset;
	bytes_to_read = min(byte_num, rem_data);
	orig_offset = iterator->offset;
	skip = orig_offset;

	for_each_sg(iterator->sg, sg, iterator->num_sgs, i) {
		struct mausb_payload_chunk *data_chunk;
		u32 sg_off;
		u32 chunk_len;

		if (!bytes_to_read)
			break;

		if (skip >= sg->length) {
			skip -= sg->length;
			continue;
		}
		sg_off = skip;
		skip = 0;

		if (IS_ENABLED(CONFIG_HIGHMEM) && PageHighMem(sg_page(sg))) {
			mausb_cleanup_chunks_list(data_chunks_list);
			*data_chunks_num = 0;
			iterator->offset = orig_offset;
			return -EFAULT;
		}

		chunk_len = min(bytes_to_read, sg->length - sg_off);
		data_chunk = kzalloc(sizeof(*data_chunk), GFP_KERNEL);
		if (!data_chunk) {
			mausb_cleanup_chunks_list(data_chunks_list);
			*data_chunks_num = 0;
			iterator->offset = orig_offset;
			return -ENOMEM;
		}

		data_chunk->kvec.iov_base = (u8 *)sg_virt(sg) + sg_off;
		data_chunk->kvec.iov_len = chunk_len;

		++(*data_chunks_num);
		list_add_tail(&data_chunk->list_entry, data_chunks_list);

		bytes_to_read -= chunk_len;
		iterator->offset += chunk_len;
	}

	return 0;
}

static u32 mausb_write_virtual_buffer(struct mausb_data_iter *iterator,
				      void *buffer, u32 size)
{
	u32 rem_space   = 0;
	u32 write_count = 0;

	if (!buffer || !size)
		return write_count;

	rem_space   = iterator->length - iterator->offset;
	write_count = min(size, rem_space);

	if (write_count > 0) {
		void *location = shift_ptr(iterator->buffer, iterator->offset);

		memcpy(location, buffer, write_count);
		iterator->offset += write_count;
	}

	return write_count;
}

static u32 mausb_write_scatterlist_buffer(struct mausb_data_iter *iterator,
					  void *buffer, u32 size)
{
	u32 rem_space;
	u32 write_count;

	if (!buffer || !size)
		return 0;

	rem_space = iterator->length - iterator->offset;
	write_count = min(size, rem_space);
	if (!write_count)
		return 0;

	write_count = sg_pcopy_from_buffer(iterator->sg, iterator->num_sgs,
					   buffer, write_count,
					   iterator->offset);
	iterator->offset += write_count;
	return write_count;
}

static inline bool mausb_iter_use_sg(const struct mausb_data_iter *iterator)
{
	return iterator->sg && iterator->num_sgs != 0;
}

int mausb_data_iterator_read(struct mausb_data_iter *iterator,
			     u32 byte_num,
			     struct list_head *data_chunks_list,
			     u32 *data_chunks_num)
{
	if (mausb_iter_use_sg(iterator))
		return mausb_read_scatterlist_buffer(iterator, byte_num,
						     data_chunks_list,
						     data_chunks_num);
	if (iterator->buffer)
		return mausb_read_virtual_buffer(iterator, byte_num,
						 data_chunks_list,
						 data_chunks_num);

	*data_chunks_num = 0;
	if (!data_chunks_list)
		return -EINVAL;
	INIT_LIST_HEAD(data_chunks_list);
	return 0;
}

u32 mausb_data_iterator_write(struct mausb_data_iter *iterator, void *buffer,
			      u32 length)
{
	if (mausb_iter_use_sg(iterator))
		return mausb_write_scatterlist_buffer(iterator, buffer, length);
	if (iterator->buffer)
		return mausb_write_virtual_buffer(iterator, buffer, length);

	return 0;
}

void mausb_data_iterator_seek(struct mausb_data_iter *iterator,
			      u32 seek_delta)
{
	if (mausb_iter_use_sg(iterator) || iterator->buffer)
		iterator->offset += min(seek_delta, iterator->length -
						    iterator->offset);
}

static void mausb_calculate_buffer_length(struct mausb_data_iter *iterator)
{
	if (mausb_iter_use_sg(iterator)) {
		struct scatterlist *sg;
		unsigned int i;
		u32 sg_len = 0;

		for_each_sg(iterator->sg, sg, iterator->num_sgs, i) {
			if (check_add_overflow(sg_len, sg->length, &sg_len)) {
				sg_len = U32_MAX;
				break;
			}
		}
		iterator->length = min(iterator->buffer_len, sg_len);
	} else if (iterator->buffer) {
		iterator->length = iterator->buffer_len;
	} else {
		iterator->length = 0;
	}
}

void mausb_init_data_iterator(struct mausb_data_iter *iterator, void *buffer,
			      u32 buffer_len, struct scatterlist *sg,
			      unsigned int num_sgs)
{
	iterator->offset     = 0;
	iterator->buffer     = buffer;
	iterator->buffer_len = buffer_len;
	iterator->length     = 0;
	iterator->sg	     = sg;
	iterator->num_sgs    = num_sgs;

	mausb_calculate_buffer_length(iterator);
}

void mausb_uninit_data_iterator(struct mausb_data_iter *iterator)
{
	iterator->offset     = 0;
	iterator->length     = 0;
	iterator->buffer     = NULL;
	iterator->buffer_len = 0;
	iterator->sg	     = NULL;
	iterator->num_sgs    = 0;
}

void mausb_reset_data_iterator(struct mausb_data_iter *iterator)
{
	iterator->offset = 0;
}

u32 mausb_data_iterator_length(struct mausb_data_iter *iterator)
{
	return iterator->length;
}

static int mausb_ring_buffer_get(struct mausb_ring_buffer *ring,
				 struct mausb_event *event)
{
	unsigned long flags;

	spin_lock_irqsave(&ring->lock, flags);
	if (CIRC_CNT(ring->head, ring->tail, MAUSB_RING_BUFFER_SIZE) < 1) {
		spin_unlock_irqrestore(&ring->lock, flags);
		return -ENOSPC;
	}
	memcpy(event, ring->to_user_buffer + ring->tail, sizeof(*event));
	dev_vdbg(mausb_host_dev.this_device, "HEAD=%d, TAIL=%d", ring->head,
		 ring->tail);
	ring->tail = (ring->tail + 1) & (MAUSB_RING_BUFFER_SIZE - 1);
	dev_vdbg(mausb_host_dev.this_device, "HEAD=%d, TAIL=%d", ring->head,
		 ring->tail);
	spin_unlock_irqrestore(&ring->lock, flags);
	return 0;
}

int mausb_ring_buffer_init(struct mausb_ring_buffer *ring)
{
	unsigned int page_order =
		mausb_get_page_order(2 * MAUSB_RING_BUFFER_SIZE,
				     sizeof(struct mausb_event));
	ring->to_user_buffer =
		(struct mausb_event *)__get_free_pages(GFP_KERNEL, page_order);
	if (!ring->to_user_buffer)
		return -ENOMEM;
	ring->from_user_buffer = ring->to_user_buffer + MAUSB_RING_BUFFER_SIZE;
	ring->head = 0;
	ring->tail = 0;
	ring->current_from_user = 0;
	ring->buffer_full = false;
	kref_init(&ring->refcount);
	atomic_set(&ring->vma_count, 0);
	INIT_LIST_HEAD(&ring->list_entry);
	spin_lock_init(&ring->lock);

	return 0;
}

int mausb_ring_buffer_put(struct mausb_ring_buffer *ring,
			  struct mausb_event *event)
{
	unsigned long flags;

	spin_lock_irqsave(&ring->lock, flags);

	if (ring->buffer_full) {
		dev_err_ratelimited(mausb_host_dev.this_device,
				    "Ring buffer is full");
		spin_unlock_irqrestore(&ring->lock, flags);
		return -ENOSPC;
	}

	if (CIRC_SPACE(ring->head, ring->tail, MAUSB_RING_BUFFER_SIZE) < 2) {
		dev_err(mausb_host_dev.this_device, "Ring buffer capacity exceeded, disconnecting device");
		ring->buffer_full = true;
		mausb_disconect_event_unsafe(ring, event->madev_addr);
		ring->head = (ring->head + 1) & (MAUSB_RING_BUFFER_SIZE - 1);
		spin_unlock_irqrestore(&ring->lock, flags);
		return -ENOSPC;
	}
	memcpy(ring->to_user_buffer + ring->head, event, sizeof(*event));
	dev_vdbg(mausb_host_dev.this_device, "HEAD=%d, TAIL=%d",
		 ring->head, ring->tail);
	ring->head = (ring->head + 1) & (MAUSB_RING_BUFFER_SIZE - 1);
	dev_vdbg(mausb_host_dev.this_device, "HEAD=%d, TAIL=%d",
		 ring->head, ring->tail);
	spin_unlock_irqrestore(&ring->lock, flags);
	return 0;
}

int mausb_ring_buffer_move_tail(struct mausb_ring_buffer *ring, u32 count)
{
	unsigned long flags;

	spin_lock_irqsave(&ring->lock, flags);
	if (CIRC_CNT(ring->head, ring->tail, MAUSB_RING_BUFFER_SIZE) < count) {
		spin_unlock_irqrestore(&ring->lock, flags);
		return -ENOSPC;
	}
	dev_vdbg(mausb_host_dev.this_device, "old HEAD=%d, TAIL=%d",
		 ring->head, ring->tail);
	ring->tail = (ring->tail + (int)count) & (MAUSB_RING_BUFFER_SIZE - 1);
	dev_vdbg(mausb_host_dev.this_device, "new HEAD=%d, TAIL=%d",
		 ring->head, ring->tail);
	spin_unlock_irqrestore(&ring->lock, flags);
	return 0;
}

void mausb_ring_buffer_cleanup(struct mausb_device *dev)
{
	struct mausb_event event;

	while (mausb_ring_buffer_get(dev->ring_buffer, &event) == 0)
		mausb_cleanup_ring_buffer_event(dev, &event);
}

static void mausb_ring_buffer_destroy(struct mausb_ring_buffer *ring)
{
	unsigned int page_order =
		mausb_get_page_order(2 * MAUSB_RING_BUFFER_SIZE,
				     sizeof(struct mausb_event));
	if (ring && ring->to_user_buffer)
		free_pages((unsigned long)ring->to_user_buffer, page_order);
}

static void mausb_ring_buffer_release(struct kref *kref)
{
	struct mausb_ring_buffer *ring =
		container_of(kref, struct mausb_ring_buffer, refcount);

	mausb_ring_buffer_destroy(ring);
	kfree(ring);
}

void mausb_get_ring_buffer(struct mausb_ring_buffer *ring)
{
	kref_get(&ring->refcount);
}

void mausb_put_ring_buffer(struct mausb_ring_buffer *ring)
{
	if (ring)
		kref_put(&ring->refcount, mausb_ring_buffer_release);
}

void mausb_cleanup_ring_buffer_event(struct mausb_device *dev,
				     struct mausb_event *event)
{
	dev_dbg(mausb_host_dev.this_device, "Cleanup ring buffer event=%d",
		event->type);
	switch (event->type) {
	case MAUSB_EVENT_TYPE_SEND_DATA_MSG:
		mausb_cleanup_send_data_msg_event(dev, event);
		break;
	case MAUSB_EVENT_TYPE_RECEIVED_DATA_MSG:
		mausb_cleanup_received_data_msg_event(dev, event);
		break;
	case MAUSB_EVENT_TYPE_DELETE_DATA_TRANSFER:
		mausb_cleanup_delete_data_transfer_event(dev, event);
		break;
	case MAUSB_EVENT_TYPE_NONE:
		break;
	default:
		dev_warn(mausb_host_dev.this_device, "Unknown event type");
		break;
	}
}

void mausb_disconect_event_unsafe(struct mausb_ring_buffer *ring,
				  uint8_t madev_addr)
{
	struct mausb_event disconnect_event;
	struct mausb_device *dev = mausb_get_dev_from_addr_unsafe(madev_addr);

	if (!dev) {
		dev_err(mausb_host_dev.this_device, "Device not found, madev_addr=%#x",
			madev_addr);
		return;
	}

	disconnect_event.type = MAUSB_EVENT_TYPE_DEV_DISCONNECT;
	disconnect_event.status = -EINVAL;
	disconnect_event.madev_addr = madev_addr;

	memcpy(ring->to_user_buffer + ring->head, &disconnect_event,
	       sizeof(disconnect_event));

	dev_dbg(mausb_host_dev.this_device, "Adding hcd_disconnect_work to dev workq, madev_addr=%#x",
		madev_addr);
	queue_work(dev->workq, &dev->hcd_disconnect_work);
}
