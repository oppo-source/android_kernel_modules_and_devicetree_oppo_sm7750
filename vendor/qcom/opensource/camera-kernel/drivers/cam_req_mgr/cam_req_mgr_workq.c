// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 */
#include <linux/cpumask.h>
#include <linux/sched.h>
#include <uapi/linux/sched/types.h>
#include "cam_req_mgr_workq.h"
#include "cam_debug_util.h"
#include "cam_common_util.h"
#include "cam_mem_mgr_api.h"
#ifndef OPLUS_FEATURE_CAMERA_COMMON
#include <linux/sched/types.h>
struct sched_param {
	int sched_priority;
};
#endif


#define WORKQ_ACQUIRE_LOCK(workq, flags) {\
	if ((workq)->in_irq) \
		spin_lock_irqsave(&(workq)->lock_bh, (flags)); \
	else \
		spin_lock_bh(&(workq)->lock_bh); \
}

#define WORKQ_RELEASE_LOCK(workq, flags) {\
	if ((workq)->in_irq) \
		spin_unlock_irqrestore(&(workq)->lock_bh, (flags)); \
	else	\
		spin_unlock_bh(&(workq)->lock_bh); \
}

#ifndef OPLUS_FEATURE_CAMERA_COMMON
static int cam_req_mgr_thread(void *data)
{
	struct cam_req_mgr_core_workq *workq = (struct cam_req_mgr_core_workq *)data;
	struct sched_param param = { .sched_priority = 1 };//prio=98
	sched_setscheduler_nocheck(current, SCHED_FIFO, &param);
	set_current_state(TASK_INTERRUPTIBLE);
	schedule();

	while(1)
	{
		 // trace_begin("cam_req_mgr_thread workq_name: %s",workq->workq_name);
		set_current_state(TASK_INTERRUPTIBLE);
		if (!kthread_should_stop()) {
			cam_req_mgr_process_workq(&(workq->work));
			schedule();
		}
		set_current_state(TASK_RUNNING);
		if (kthread_should_stop())
			break;
		cam_req_mgr_process_workq(&(workq->work));
		// trace_end();
	}

	return 0;
}
#endif

struct crm_workq_task *cam_req_mgr_workq_get_task(
	struct cam_req_mgr_core_workq *workq)
{
	struct crm_workq_task *task = NULL;
	unsigned long flags = 0;

	if (!workq)
		return NULL;

	WORKQ_ACQUIRE_LOCK(workq, flags);
	if (list_empty(&workq->task.empty_head))
		goto end;

	task = list_first_entry(&workq->task.empty_head,
		struct crm_workq_task, entry);
	if (task) {
		atomic_sub(1, &workq->task.free_cnt);
		list_del_init(&task->entry);
	}

end:
	WORKQ_RELEASE_LOCK(workq, flags);

	return task;
}

static void cam_req_mgr_workq_put_task(struct crm_workq_task *task)
{
	struct cam_req_mgr_core_workq *workq =
		(struct cam_req_mgr_core_workq *)task->parent;
	unsigned long flags = 0;

	list_del_init(&task->entry);
	task->cancel = 0;
	task->process_cb = NULL;
	task->priv = NULL;
	WORKQ_ACQUIRE_LOCK(workq, flags);
	list_add_tail(&task->entry,
		&workq->task.empty_head);
	atomic_add(1, &workq->task.free_cnt);
	WORKQ_RELEASE_LOCK(workq, flags);
}

void cam_req_mgr_workq_flush(struct cam_req_mgr_core_workq *workq)
{
	if (!workq) {
		CAM_ERR(CAM_CRM, "workq is null");
		return;
	}

	atomic_set(&workq->flush, 1);
	kthread_flush_worker(workq->threadkk);
	atomic_set(&workq->flush, 0);
}

/**
 * cam_req_mgr_process_task() - Process the enqueued task
 * @task: pointer to task workq thread shall process
 */
static int cam_req_mgr_process_task(struct crm_workq_task *task)
{
	if (!task)
		return -EINVAL;

	if (task->process_cb)
		task->process_cb(task->priv, task->payload);
	else
		CAM_WARN(CAM_CRM, "FATAL:no task handler registered for workq");
	cam_req_mgr_workq_put_task(task);

	return 0;
}

/**
 * cam_req_mgr_process_workq() - main loop handling
 * @w: workqueue task pointer
 */
void cam_req_mgr_process_workq(struct kthread_work *w)
{
	struct cam_req_mgr_core_workq *workq = NULL;
	struct crm_workq_task         *task;
	unsigned long                  flags = 0;
	ktime_t                        sched_start_time;
	void                          *cb = NULL;

	if (!w) {
		CAM_ERR(CAM_CRM, "NULL task pointer can not schedule");
		return;
	}
	task = (struct crm_workq_task *)
		container_of(w, struct crm_workq_task, item);
	workq = (struct cam_req_mgr_core_workq *)(task->parent);

	cb = (void *)task->process_cb;
	cam_common_util_thread_switch_delay_detect(
		workq->workq_name, "schedule", cb,
               task->task_scheduled_ts,
               CAM_WORKQ_SCHEDULE_TIME_THRESHOLD);

	sched_start_time = ktime_get_boottime();

	if (workq->first_run) {
		struct sched_param param = {.sched_priority = 48};

		sched_setscheduler(current, SCHED_FIFO, &param);
		workq->first_run = false;
 	}

	atomic_sub(1, &workq->task.pending_cnt);
	WORKQ_ACQUIRE_LOCK(workq, flags);
	list_del_init(&task->entry);
	WORKQ_RELEASE_LOCK(workq, flags);
	if (!unlikely(atomic_read(&workq->flush)))
		cam_req_mgr_process_task(task);
	cam_common_util_thread_switch_delay_detect(
		workq->workq_name, "execution", cb,
		sched_start_time,
		CAM_WORKQ_SCHEDULE_TIME_THRESHOLD);

	CAM_DBG(CAM_CRM, "processed task %pK free_cnt %d",
		task, atomic_read(&workq->task.free_cnt));
}

int cam_req_mgr_workq_enqueue_task(struct crm_workq_task *task,
	void *priv, int32_t prio)
{
	int rc = 0;
	struct cam_req_mgr_core_workq *workq = NULL;
	unsigned long flags = 0;

	if (!task) {
		CAM_WARN(CAM_CRM, "NULL task pointer can not schedule");
		return -EINVAL;
	}
	workq = (struct cam_req_mgr_core_workq *)task->parent;
	if (!workq) {
		CAM_DBG(CAM_CRM, "NULL workq pointer suspect mem corruption");
		return -EINVAL;
	}

	if (task->cancel == 1 || atomic_read(&workq->flush)) {
		rc = 0;
		goto abort;
	}
	task->priv = priv;
	task->priority =
		(prio < CRM_TASK_PRIORITY_MAX && prio >= CRM_TASK_PRIORITY_0)
		? prio : CRM_TASK_PRIORITY_0;
	task->task_scheduled_ts = ktime_get();

	WORKQ_ACQUIRE_LOCK(workq, flags);
	if (!workq->threadkk) {
		rc = -EINVAL;
		WORKQ_RELEASE_LOCK(workq, flags);
		goto abort;
	}


	atomic_add(1, &workq->task.pending_cnt);
	CAM_DBG(CAM_CRM, "enq task %pK pending_cnt %d",
		task, atomic_read(&workq->task.pending_cnt));

#ifndef OPLUS_FEATURE_CAMERA_COMMON
	if (workq->thread) {
		wake_up_process(workq->thread);
	} else {
		kthread_queue_work(workq->thread, &(task->item));
	}
#else
	kthread_queue_work(workq->threadkk, &(task->item));
#endif
	WORKQ_RELEASE_LOCK(workq, flags);

	return rc;
abort:
	cam_req_mgr_workq_put_task(task);
	CAM_INFO(CAM_CRM, "task aborted and queued back to pool");
	return rc;
}

int cam_req_mgr_workq_create(char *name, int32_t num_tasks,
	struct cam_req_mgr_core_workq **workq, enum crm_workq_context in_irq,
	int flags, void (*func)(struct kthread_work *w))
{
	int32_t i;
	struct crm_workq_task  *task;
	struct cam_req_mgr_core_workq *crm_workq = NULL;
	char buf[128] = "crm_workq-";

	if (!*workq) {
		crm_workq = CAM_MEM_ZALLOC(sizeof(struct cam_req_mgr_core_workq),
			GFP_KERNEL);
		if (crm_workq == NULL)
			return -ENOMEM;

		strlcat(buf, name, sizeof(buf));
		CAM_DBG(CAM_CRM, "create workque crm_workq-%s", name);
		crm_workq->threadkk = kthread_create_worker(0, name);
		if (IS_ERR(crm_workq->threadkk)) {
			kfree(crm_workq);
			return -ENOMEM;
		}
		crm_workq->first_run = true;

		/* Workq attributes initialization */
		strscpy(crm_workq->workq_name, buf, sizeof(crm_workq->workq_name));
		spin_lock_init(&crm_workq->lock_bh);
		CAM_DBG(CAM_CRM, "LOCK_DBG workq %s lock %pK",
			name, &crm_workq->lock_bh);
#ifndef OPLUS_FEATURE_CAMERA_COMMON
		mutex_init(&crm_workq->rt_lock);
		if (strstr(crm_workq->workq_name, "CRMCORE") ||
			strstr(crm_workq->workq_name, "icp_command_queue") ||
			strstr(crm_workq->workq_name, "message_queue")) {
			mutex_lock(&crm_workq->rt_lock);
			crm_workq->thread = kthread_run(cam_req_mgr_thread, crm_workq, "%s",
				crm_workq->workq_name);
			CAM_INFO(CAM_CRM, "create workqueue thread crm_workq->thread %p %p", crm_workq->thread, &crm_workq->thread);
			mutex_unlock(&crm_workq->rt_lock);
			if (IS_ERR(crm_workq->thread)) {
				CAM_ERR(CAM_CRM, "create workqueue thread failed: %s", crm_workq->workq_name);
				mutex_lock(&crm_workq->rt_lock);
				crm_workq->thread = NULL;
				mutex_unlock(&crm_workq->rt_lock);
			}
		} else {
			mutex_lock(&crm_workq->rt_lock);
			crm_workq->thread = NULL;
			mutex_unlock(&crm_workq->rt_lock);
		}
#endif

		/* Task attributes initialization */
		atomic_set(&crm_workq->task.pending_cnt, 0);
		atomic_set(&crm_workq->task.free_cnt, 0);
		INIT_LIST_HEAD(&crm_workq->task.empty_head);
		atomic_set(&crm_workq->flush, 0);
		crm_workq->in_irq = in_irq;
		crm_workq->task.num_task = num_tasks;
		crm_workq->task.pool = CAM_MEM_ZALLOC_ARRAY(crm_workq->task.num_task,
				sizeof(struct crm_workq_task), GFP_KERNEL);
		if (!crm_workq->task.pool) {
			CAM_WARN(CAM_CRM, "Insufficient memory %zu",
				sizeof(struct crm_workq_task) *
				crm_workq->task.num_task);
			CAM_MEM_FREE(crm_workq);
			return -ENOMEM;
		}

		for (i = 0; i < crm_workq->task.num_task; i++) {
			task = &crm_workq->task.pool[i];
			task->parent = (void *)crm_workq;
			/* Put all tasks in free pool */
			INIT_LIST_HEAD(&task->entry);
			cam_req_mgr_workq_put_task(task);
			kthread_init_work(&(task->item), func ? func : cam_req_mgr_process_workq);
		}
		*workq = crm_workq;
		CAM_DBG(CAM_CRM, "free tasks %d",
			atomic_read(&crm_workq->task.free_cnt));
	}

	return 0;
}

void cam_req_mgr_workq_destroy(struct cam_req_mgr_core_workq **crm_workq)
{
	unsigned long flags = 0;
	struct kthread_worker   *thread;
	struct cam_req_mgr_core_workq *workq;

	if (crm_workq && *crm_workq) {
		workq = *crm_workq;
		CAM_DBG(CAM_CRM, "destroy workque %s", workq->workq_name);
#ifndef OPLUS_FEATURE_CAMERA_COMMON
		if (workq->thread) {
			mutex_lock(&workq->rt_lock);
			CAM_INFO(CAM_CRM, "stop workqueue thread workq->thread %p", workq->thread);
			kthread_stop(workq->thread);
			workq->thread = NULL;
			mutex_unlock(&workq->rt_lock);
		}
#endif
		WORKQ_ACQUIRE_LOCK(workq, flags);
		/* prevent any processing of callbacks */
		atomic_set(&workq->flush, 1);
		if (workq->threadkk) {
			thread = workq->threadkk;
			workq->threadkk = NULL;
			WORKQ_RELEASE_LOCK(workq, flags);
			kthread_destroy_worker(thread);
			WORKQ_ACQUIRE_LOCK(workq, flags);
		}
		/* Destroy workq payload data */
		CAM_MEM_FREE(workq->task.pool[0].payload);
		CAM_MEM_FREE(workq->task.pool);

		/* Leave lists in stable state after freeing pool */
		INIT_LIST_HEAD(&workq->task.empty_head);

		*crm_workq = NULL;
		WORKQ_RELEASE_LOCK(workq, flags);
		CAM_MEM_FREE(workq);
	}
}
