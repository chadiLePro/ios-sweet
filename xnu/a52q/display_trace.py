"""V89r25: display-start checkpoints in the A52 SweetFramebuffer (after software_ui).

V89r24: the kernel stopped 2-3 s after the relaunched backboardd began using
IOMobileFramebuffer. Each AppleCLCD entry point that a new display server can
drive records its entry and exit through a52q_kp() (bsd/dev/a52q_data_proxy.c,
inert until the Metal kick arms the trace): vsync, push, compose, every
IOMobileFramebuffer method (with its selector) and the power request.
"""

TARGET = 'iokit/Kernel/arm/SweetFramebuffer.cpp'

GUARD = '''
#if defined(A52Q)
extern "C" void a52q_kp(unsigned, int);
extern "C" void a52q_kp_val(unsigned, uint32_t);
/* Entry on construction, exit on every return. */
struct A52KPGuard {
	unsigned id;
	explicit A52KPGuard(unsigned i) : id(i) { a52q_kp(id, 1); }
	~A52KPGuard() { a52q_kp(id, 0); }
};
#endif
'''


def transform(text):
    if 'A52KPGuard' in text:
        raise ValueError('display trace already applied')

    def change(old, new):
        nonlocal text
        if text.count(old) != 1:
            raise ValueError('display trace anchor changed: ' + old[:80])
        text = text.replace(old, new, 1)

    change('OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);\n',
           'OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);\n' + GUARD)
    change('AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)\n{\n#if defined(A52Q)\n',
           'AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)\n{\n#if defined(A52Q)\n\tA52KPGuard a52kp(0);\n')
    change('AppleCLCD::push()\n{\n', 'AppleCLCD::push()\n{\n\tA52KPGuard a52kp(1);\n')
    change('AppleCLCD::compose(const uint8_t *rec)\n{\n\tIOLockLock(fShadowLock);',
           'AppleCLCD::compose(const uint8_t *rec)\n{\n\tA52KPGuard a52kp(4);\n\tIOLockLock(fShadowLock);')
    change('\tuint32_t outCount = 0;\n\n\tswitch (selector) {\n\tcase kSweetFBGetLayerDefaultSurface:',
           '\tuint32_t outCount = 0;\n\n#if defined(A52Q)\n\ta52q_kp_val(0, selector);\n\tA52KPGuard a52kp(5);\n#endif\n'
           '\tswitch (selector) {\n\tcase kSweetFBGetLayerDefaultSurface:')
    change('\t\t\tbool off = args->scalarInput[0] == 0;\n',
           '\t\t\tbool off = args->scalarInput[0] == 0;\n#if defined(A52Q)\n\t\t\ta52q_kp_val(1, off ? 0 : 1);\n'
           '\t\t\tA52KPGuard a52kp_pw(6);\n#endif\n')
    return text
