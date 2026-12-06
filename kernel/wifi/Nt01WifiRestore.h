/* Back up only the files installed by manifest desktop-v7-nt01-wifi-userspace. */
static int
nt01_wifi_backup_legacy(proc_t p, user_addr_t scratch, const char *relative, const char *expected)
{
	char path[160], backup[160];
	snprintf(path, sizeof(path), "/private/var/ngpu/%s", relative);
	snprintf(backup, sizeof(backup), "%s.nt01-wifi-v7-backup", path);
	vfs_context_t ctx = vfs_context_current();
	vnode_t vp = NULLVP;
	int error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
	if (error == ENOENT) {
		return 0;
	}
	if (error) {
		return error;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	error = vnode_getattr(vp, &va, ctx);
	if (!error && (!vnode_isreg(vp) || !va.va_data_size || va.va_data_size > 4 * 1024 * 1024)) {
		error = EINVAL;
	}
	const size_t chunk = 4096;
	uint8_t *buffer = error ? NULL : kalloc_data(chunk, Z_WAITOK);
	if (!error && !buffer) {
		error = ENOMEM;
	}
	if (buffer) {
		SHA256_CTX sha;
		uint8_t digest[SHA256_DIGEST_LENGTH];
		SHA256_Init(&sha);
		for (uint64_t at = 0; !error && at < va.va_data_size; at += chunk) {
			int len = (int)MIN(chunk, va.va_data_size - at);
			int resid = 0;
			error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, len, (off_t)at, UIO_SYSSPACE,
			    IO_NOAUTH, vfs_context_ucred(ctx), &resid, p);
			if (!error && resid) {
				error = EIO;
			}
			if (!error) {
				SHA256_Update(&sha, buffer, len);
			}
		}
		SHA256_Final(digest, &sha);
		kfree_data(buffer, chunk);
		if (!error && memcmp(digest, expected, sizeof(digest))) {
			error = EINVAL;
		}
	}
	vnode_close(vp, FREAD, ctx);
	if (!error) {
		error = copyout(path, scratch + 0x600, strlen(path) + 1);
	}
	if (!error) {
		error = copyout(backup, scratch + 0x800, strlen(backup) + 1);
	}
	if (!error) {
		int32_t result = 0;
		struct renameatx_np_args args = {
			.fromfd = AT_FDCWD, .from = scratch + 0x600,
			.tofd = AT_FDCWD, .to = scratch + 0x800, .flags = RENAME_EXCL,
		};
		error = renameatx_np(p, &args, &result);
	}
	return error;
}

static void
nt01_wifi_restore_legacy(proc_t p, user_addr_t scratch)
{
	static const struct {
		const char *path;
		const char *digest;
	} files[] = {
		{ "xpc/launchd.plist",
		    "\xe8\xfd\x79\xa4\x51\x3f\xfd\x79\xc7\x7d\xa2\x0e\x26\x1f\x98\xd1"
		    "\x6f\xa7\x48\xbf\xbb\x70\xb3\xa5\x3a\x42\x98\x9f\xa3\x37\xea\x49" },
		{ "xpc/launchd.plist.sig",
		    "\xcd\x73\x1c\xd8\x67\x9e\x84\x8c\x6d\xb0\xb4\x98\xa5\x95\x45\xe9"
		    "\xb4\x48\x83\x40\xb1\xe8\xf9\xb5\x86\x26\x55\xce\xa3\x57\x98\xf7" },
		{ "wifi-bin/unixnu-wpa_supplicant",
		    "\xfd\x3f\x40\xbf\xe5\x49\x49\xb0\x12\x35\x24\xa0\xc4\xcf\x59\xd9"
		    "\x5c\x96\xdc\x57\x7d\x31\xac\x6d\xc5\x49\xbd\xbe\x05\xe8\x88\x86" },
		{ "daemons/org.unixnu.wifi.supplicant.plist",
		    "\x9f\xcc\x21\x7f\x1f\x19\xb7\x55\xd4\x85\xdc\x18\x29\xa8\x60\xb5"
		    "\x87\xee\x41\x10\xd9\xe7\x19\x8f\x75\xab\xac\xf5\x2a\xa5\x0c\x0a" },
		{ "etc/wifi/wpa_supplicant.conf",
		    "\xe9\xc9\xe9\xcb\xef\x32\xeb\xce\x39\x04\x6d\xf8\x48\xcf\xeb\x29"
		    "\xac\x00\xe9\x65\x11\xb3\x1c\x42\x2d\x47\x76\x3a\x53\x12\x53\x2f" },
	};
	unsigned failed = 0;
	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
		int error = nt01_wifi_backup_legacy(p, scratch, files[i].path, files[i].digest);
		if (error) {
			failed++;
			printf("NT01_WIFI_RESTORE %s error=%d\n", files[i].path, error);
		}
	}
	printf("NT01_WIFI_RESTORE failed=%u\n", failed);
}
