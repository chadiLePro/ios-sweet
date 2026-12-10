"""V89r23: trace the exit of a process killed by the A52 Metal kick.

V89r21/r22 hung the whole kernel within 5 s of SIGKILL backboardd. Each step
of the killed pid's exit (exit_with_reason, task_terminate_internal, proc_exit)
and every IOUserClient::clientDied while the trace is armed calls a52q_kt()
(bsd/dev/a52q_data_proxy.c), which records it in a ring and writes the ring to
a RAM-console late slot at once. No behaviour change; inert until armed.
"""

EXIT = 'bsd/kern/kern_exit.c'
TASK = 'osfmk/kern/task.c'
IOKIT = 'iokit/Kernel/IOUserClient.cpp'

DECL_C = '\n#if defined(ARM64_BOARD_CONFIG_A52Q)\nextern void a52q_kt(int, const char *, const char *);\n#endif\n'
DECL_CXX = '\n#if defined(ARM64_BOARD_CONFIG_A52Q)\nextern "C" void a52q_kt(int, const char *, const char *);\n#endif\n'


def kt(indent, pid, tag, detail='NULL'):
    return f'#if defined(ARM64_BOARD_CONFIG_A52Q)\n{indent}a52q_kt({pid}, "{tag}", {detail});\n#endif\n'


def _edit(text, name, pairs):
    for old, new in pairs:
        if text.count(old) != 1:
            raise ValueError(f'{name}: kick trace anchor changed: {old[:70]!r}')
        text = text.replace(old, new, 1)
    return text


def _decl(text, name, decl, after):
    if 'a52q_kt(' in text:
        raise ValueError(f'{name}: kick trace already applied')
    if text.count(after) != 1:
        raise ValueError(f'{name}: kick trace include anchor changed')
    return text.replace(after, after + decl, 1)


def exit_c(text):
    text = _decl(text, EXIT, DECL_C, '#include <sys/kdebug.h>\n')
    return _edit(text, EXIT, [
        ('\tproc_prepareexit(p, rv, perf_notify);\n\n\t/* Last thread to terminate will call proc_exit() */\n'
         '\ttask_terminate_internal(task);\n\n\treturn 0;\n}',
         kt('\t', 'proc_getpid(p)', 'xr-prep') +
         '\tproc_prepareexit(p, rv, perf_notify);\n' + kt('\t', 'proc_getpid(p)', 'xr-term') +
         '\n\t/* Last thread to terminate will call proc_exit() */\n'
         '\ttask_terminate_internal(task);\n' + kt('\t', 'proc_getpid(p)', 'xr-done') +
         '\n\treturn 0;\n}'),
        ('#if DEVELOPMENT || DEBUG\n\tproc_exit_lpexit_check(pid, PELS_POS_START);\n#endif\n',
         '#if DEVELOPMENT || DEBUG\n\tproc_exit_lpexit_check(pid, PELS_POS_START);\n#endif\n' + kt('\t', 'pid', 'pe-start')),
        ('\tproc_refdrain(p);\n', '\tproc_refdrain(p);\n' + kt('\t', 'pid', 'pe-drained')),
        ('\tfdt_invalidate(p);\n', kt('\t', 'pid', 'pe-fdt') + '\tfdt_invalidate(p);\n' + kt('\t', 'pid', 'pe-fdt-ok')),
        ('\tset_bsdtask_info(task, NULL);\n', kt('\t', 'pid', 'pe-detach') + '\tset_bsdtask_info(task, NULL);\n'),
        ('\tproc_rele(pp);\n#if DEVELOPMENT || DEBUG\n\tproc_exit_lpexit_check(pid, PELS_POS_END);\n#endif\n}',
         '\tproc_rele(pp);\n' + kt('\t', 'pid', 'pe-end') +
         '#if DEVELOPMENT || DEBUG\n\tproc_exit_lpexit_check(pid, PELS_POS_END);\n#endif\n}'),
    ])


def task_c(text):
    text = _decl(text, TASK, DECL_C + '#if defined(ARM64_BOARD_CONFIG_A52Q)\nextern int task_pid(task_t);\n#endif\n',
                 '#include <kern/task.h>\n')
    return _edit(text, TASK, [
        ('\ttask_hold_locked(task);\n\ttask->active = FALSE;\n\tipc_task_disable(task);\n',
         '\ttask_hold_locked(task);\n\ttask->active = FALSE;\n\tipc_task_disable(task);\n' + kt('\t', 'task_pid(task)', 'tt-held')),
        ('\t *\tDestroy the IPC space, leaving just a reference for it.\n\t */\n\tipc_space_terminate(task->itk_space);\n',
         '\t *\tDestroy the IPC space, leaving just a reference for it.\n\t */\n' + kt('\t', 'task_pid(task)', 'tt-ipc') +
         '\tipc_space_terminate(task->itk_space);\n' + kt('\t', 'task_pid(task)', 'tt-ipc-ok')),
        ('\tvm_map_terminate(task->map);\n\n\t/* release our shared region */\n',
         kt('\t', 'task_pid(task)', 'tt-vm') + '\tvm_map_terminate(task->map);\n' + kt('\t', 'task_pid(task)', 'tt-vm-ok') +
         '\n\t/* release our shared region */\n'),
    ])


def iokit(text):
    text = _decl(text, IOKIT, DECL_CXX, '#include <IOKit/IOUserClient.h>\n')
    return _edit(text, IOKIT, [
        ('\tif (sharedInstance || OSCompareAndSwap8(0, 1, &closed)) {\n\t\tret = clientClose();\n\t}\n',
         '\tif (sharedInstance || OSCompareAndSwap8(0, 1, &closed)) {\n' +
         kt('\t\t', '-1', '<', 'getMetaClass()->getClassName()') +
         '\t\tret = clientClose();\n' +
         kt('\t\t', '-1', '>', 'getMetaClass()->getClassName()') + '\t}\n'),
    ])
