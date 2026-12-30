/* In place of ntfs-3g's: no messages. Their texts are 50 KB; errno says what is
 * wrong, and ntfsd's own log the rest. */
#ifndef _LOGGING_H_
#define _LOGGING_H_
#define ntfs_log_critical(...) ((void)0)
#define ntfs_log_error(...) ((void)0)
#define ntfs_log_warning(...) ((void)0)
#define ntfs_log_perror(...) ((void)0)
#define ntfs_log_info(...) ((void)0)
#define ntfs_log_quiet(...) ((void)0)
#define ntfs_log_verbose(...) ((void)0)
#define ntfs_log_progress(...) ((void)0)
#define ntfs_log_debug(...) ((void)0)
#define ntfs_log_trace(...) ((void)0)
#define ntfs_log_enter(...) ((void)0)
#define ntfs_log_leave(...) ((void)0)
#define ntfs_log_early_error(...) ((void)0)
#endif
