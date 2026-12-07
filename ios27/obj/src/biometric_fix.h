/*
 * Guard against BiometricKit deadlocks when biometrickitd / pearld are not present.
 * Without those daemons on HakiOS, -[BiometricKitXPCClient connect] blocks indefinitely inside
 * NSXPCConnection/libxpc while holding @synchronized(self), stalling SpringBoard's main thread
 * and dozens of GCD workers in both SpringBoard and backboardd.
 */
#ifndef HAKIOS_BIOMETRIC_FIX_H
#define HAKIOS_BIOMETRIC_FIX_H

#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define BK_XPC_CLIENT_CONNECT_AT 0x1d23a0d6cUL /* -[BiometricKitXPCClient connect], unslid (24B119) */

static int
hk_biometric_connect(__unused id self, __unused SEL _cmd)
{
	return 1;
}

static void
biometric_fix_try(uintptr_t cache_slide, void (*tell)(const char *format, ...))
{
	static bool done = false;
	Class cls;
	Method m;
	IMP orig;

	if (done) {
		return;
	}
	cls = objc_getClass("BiometricKitXPCClient");
	if (cls == Nil) {
		return;
	}
	done = true;
	m = class_getInstanceMethod(cls, sel_registerName("connect"));
	orig = m ? method_getImplementation(m) : NULL;
	if (orig == NULL || (uintptr_t)orig != BK_XPC_CLIENT_CONNECT_AT + cache_slide) {
		tell("hakios: -[BiometricKitXPCClient connect]: found %#lx, expected %#lx; left alone\n",
		    orig ? (uintptr_t)orig - cache_slide : 0UL, BK_XPC_CLIENT_CONNECT_AT);
		return;
	}
	method_setImplementation(m, (IMP)hk_biometric_connect);
	tell("hakios: BiometricKit disabled in %s (no biometrickitd/pearld)\n", getprogname());
}

#endif /* HAKIOS_BIOMETRIC_FIX_H */
