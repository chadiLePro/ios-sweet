/* A52Q process sampler, osfmk half (V65). Included at the end of
 * osfmk/kern/exception.c for ARM64_BOARD_CONFIG_A52Q only. Adapted from the
 * Redmi sweet_sample_task, but formats into a caller buffer instead of the
 * nearly full RAM console: a52q_data_proxy.c appends it to /var.
 * Per thread: kernel state, block hint (kern/block_hint.h), priority, wait
 * event, then the saved user pc/lr/sp and a frame-pointer backtrace. The
 * header carries the shared region slide and main mach header for
 * symbolication (tools/sweet-crash.py style).
 */
#include <stdarg.h>
#include <vm/vm_shared_region.h>
#include <arm/thread.h>

extern int vsnprintf(char *, size_t, const char *, va_list); /* as osfmk/kern/debug.c */

extern uint32_t c_segment_pages_compressed;
extern uint32_t c_segment_count;
extern unsigned int vm_page_free_count;
extern unsigned int vm_page_active_count;
extern unsigned int vm_page_inactive_count;
extern unsigned int vm_page_wire_count;

size_t a52q_sample_vm(char *out, size_t cap);
size_t a52q_sample_task(const char *name, int pid, task_t task, char *out, size_t cap);
static void a52q_sample_append(char *out, size_t cap, size_t *n, const char *fmt, ...) __printflike(4, 5);

static void
a52q_sample_append(char *out, size_t cap, size_t *n, const char *fmt, ...)
{
	if (*n + 1 >= cap) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	int k = vsnprintf(out + *n, cap - *n, fmt, ap);
	va_end(ap);
	if (k > 0) {
		*n += ((size_t)k < cap - *n) ? (size_t)k : cap - *n - 1;
	}
}

size_t
a52q_sample_vm(char *out, size_t cap)
{
	size_t n = 0;
	a52q_sample_append(out, cap, &n,
	    "VM free=%u active=%u inactive=%u wired=%u compressed=%u segs=%u\n",
	    vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
	    vm_page_wire_count, c_segment_pages_compressed, c_segment_count);
	return n;
}

size_t
a52q_sample_task(const char *name, int pid, task_t task, char *out, size_t cap)
{
	size_t n = 0;
	vm_map_t map = get_task_map(task);
	uint64_t slide = 0;
	int tn = 0;
	thread_t thread;
	vm_shared_region_t sr = vm_shared_region_get(task);

	if (sr != NULL) {
		slide = sr->sr_slide;
		vm_shared_region_deallocate(sr);
	}
	a52q_sample_append(out, cap, &n, "SMP %s[%d] slide 0x%llx mh 0x%llx\n",
	    name, pid, slide, task->mach_header_vm_address);

	task_lock(task);
	queue_iterate(&task->threads, thread, thread_t, task_threads) {
		arm_saved_state_t *ss = find_user_regs(thread);
		a52q_sample_append(out, cap, &n, "SMP %s t%d id %llu st 0x%x hint 0x%x pri %d ev 0x%llx",
		    name, tn++, thread->thread_id, thread->state, (unsigned int)thread->block_hint,
		    thread->sched_pri, (unsigned long long)thread->wait_event);
		if (ss != NULL && is_saved_state64(ss)) {
			uint64_t fp = get_saved_state_fp(ss);
			a52q_sample_append(out, cap, &n, " pc 0x%llx lr 0x%llx sp 0x%llx bt",
			    get_saved_state_pc(ss), get_saved_state_lr(ss), get_saved_state_sp(ss));
			for (int i = 0; i < 16 && fp != 0 && (fp & 7) == 0; i++) {
				uint64_t frame[2];
				if (vm_map_read_user(map, fp, frame, sizeof(frame)) != KERN_SUCCESS) {
					break;
				}
				a52q_sample_append(out, cap, &n, " 0x%llx", frame[1]);
				if (frame[0] <= fp) {
					break;
				}
				fp = frame[0];
			}
		}
		a52q_sample_append(out, cap, &n, "\n");
	}
	task_unlock(task);
	return n;
}
