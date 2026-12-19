// SPDX-License-Identifier: APSL-2.0
/*
 * XnuSandbox: a "Sandbox" MAC policy for the hosted XNU's open-source kernel collection.
 *
 * Apple's Sandbox.kext is closed and is not in the free collection. libsystem_sandbox reaches it with
 * __mac_syscall("Sandbox", call, args), which the kernel answers with ENOPOLICY when no policy of that name is
 * registered, and launchd (and every daemon) reads that as a denial: "denied lookup ... error = 159: Sandbox
 * restriction" for com.apple.logd, notification_center, opendirectoryd and com.apple.windowserver, so WindowServer is
 * never started. This policy answers those calls as a process with no sandbox does.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <mach/kmod.h>
#include <security/mac_policy.h>
#include <libkern/libkern.h>

/*
 * security.mac.sandbox.sentinel: Sandbox.kext publishes a random string there, and the Security framework looks it up
 * (sysctlbyname) while creating a keychain. Without it the creation is rolled back, the file deleted, and
 * Tahoe Recovery's recoveryosd, which cannot get root's login keychain, reboots the machine. The oids are spelled out:
 * this kernel's SYSCTL_NODE/SYSCTL_STRING add a startup linker-set entry, which a kext cannot carry.
 */
extern struct sysctl_oid_list sysctl__security_mac_children;
static struct sysctl_oid_list sb_children;
static char sb_sentinel[16];

static struct sysctl_oid sb_node_oid = {
	.oid_parent = &sysctl__security_mac_children,
	.oid_number = OID_AUTO,
	.oid_kind = CTLTYPE_NODE | CTLFLAG_RW | CTLFLAG_LOCKED,
	.oid_arg1 = &sb_children,
	.oid_name = "sandbox",
	.oid_fmt = "N",
	.oid_descr = "Sandbox",
	.oid_version = SYSCTL_OID_VERSION,
};

static struct sysctl_oid sb_sentinel_oid = {
	.oid_parent = &sb_children,
	.oid_number = OID_AUTO,
	.oid_kind = CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
	.oid_arg1 = sb_sentinel,
	.oid_arg2 = sizeof(sb_sentinel),
	.oid_name = "sentinel",
	.oid_handler = sysctl_handle_string,
	.oid_fmt = "A",
	.oid_descr = "",
	.oid_version = SYSCTL_OID_VERSION,
};

#define SB_LOG_MAX 8

static int sb_logged;

static int
sb_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	uint64_t w[6] = { 0 };
	char name[MAXCOMLEN + 1] = "?";

	if (sb_logged < SB_LOG_MAX) {
		sb_logged++;
		proc_name(proc_pid(p), name, sizeof(name));
		(void)copyin(arg, w, sizeof(w));
		printf("Sandbox: call %d from %s[%d] arg %llx: %llx %llx %llx %llx %llx %llx\n", call, name, proc_pid(p),
		    (unsigned long long)arg, w[0], w[1], w[2], w[3], w[4], w[5]);
	}
	return 0;
}

static struct mac_policy_ops sb_ops = {
	.mpo_policy_syscall = sb_policy_syscall,
};

static struct mac_policy_conf sb_policy = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "XNU Linux Sandbox (nothing is sandboxed)",
	.mpc_labelnames = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops = &sb_ops,
	.mpc_loadtime_flags = 0,
	.mpc_field_off = NULL,
	.mpc_runtime_flags = 0,
};

static mac_policy_handle_t sb_handle;

kern_return_t
native_kext_start(kmod_info_t *ki, void *d)
{
	int error;

	(void)ki;
	error = mac_policy_register(&sb_policy, &sb_handle, d);
	if (error != 0) {
		printf("XnuSandbox: policy registration failed (%d)\n", error);
		return KERN_FAILURE;
	}
	{
		uint32_t r = (uint32_t)random();

		snprintf(sb_sentinel, sizeof(sb_sentinel), ".sb-%08x", r);
	}
	sysctl_register_oid(&sb_node_oid);
	sysctl_register_oid(&sb_sentinel_oid);
	printf("XnuSandbox: Sandbox policy registered\n");
	return KERN_SUCCESS;
}

kern_return_t
native_kext_stop(kmod_info_t *ki, void *d)
{
	(void)ki;
	(void)d;
	return KERN_FAILURE;
}
