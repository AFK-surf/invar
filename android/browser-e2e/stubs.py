# A C source of no-op JNI functions, one for each native method of the dev.invar classes in the folder given (javap's
# signatures), for e2e.sh's stub of the app's native library: what returns a value returns 0 or null.
import os, subprocess, sys, re
root = sys.argv[1]
out = ['#include <jni.h>', '#include <stddef.h>']
def mangle(s):
    r = []
    for ch in s:
        if ch == '_': r.append('_1')
        elif ch == '/' or ch == '.': r.append('_')
        elif ch == '$': r.append('_00024')
        elif ch.isalnum(): r.append(ch)
        else: r.append('_0%04x' % ord(ch))
    return ''.join(r)
for dp, _, fs in os.walk(os.path.join(root, 'dev/invar')):
    for f in fs:
        if not f.endswith('.class'): continue
        cls = os.path.relpath(os.path.join(dp, f[:-6]), root)
        txt = subprocess.run(['javap', '-s', '-p', '-cp', root, cls.replace('/', '.')], capture_output=True, text=True).stdout
        lines = txt.split('\n')
        for i, l in enumerate(lines):
            if ' native ' not in l: continue
            name = l.split('(')[0].split()[-1]
            desc = lines[i + 1].strip().split(':', 1)[1].strip()
            ret = desc.split(')')[1]
            if cls == 'dev/invar/Native' and name == 'postBytesWithData':
                out.append(
                    'JNIEXPORT void JNICALL Java_dev_invar_Native_postBytesWithData('
                    'JNIEnv *e, jclass c, jstring ch, jbyteArray json, jbyteArray data) { '
                    '(void)c; jclass cls = (*e)->FindClass(e, "dev/invar/BrowserE2E"); '
                    'if (!cls) { (*e)->ExceptionClear(e); return; } '
                    'jmethodID m = (*e)->GetStaticMethodID(e, cls, "onPostBytesWithData", '
                    '"(Ljava/lang/String;[B[B)V"); '
                    'if (m) (*e)->CallStaticVoidMethod(e, cls, m, ch, json, data); '
                    '(*e)->DeleteLocalRef(e, cls); }'
                )
                continue
            ctype = {'V': 'void', 'Z': 'jboolean', 'I': 'jint', 'J': 'jlong', 'F': 'jfloat', 'D': 'jdouble', 'B': 'jbyte', 'S': 'jshort', 'C': 'jchar'}.get(ret, 'jobject')
            body = '' if ctype == 'void' else ' return 0;'
            out.append('JNIEXPORT %s JNICALL Java_%s_%s(JNIEnv *e, jobject c, ...) {%s }' % (ctype, mangle(cls), mangle(name), body))
print('\n'.join(out))
