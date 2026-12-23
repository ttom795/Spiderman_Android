/* Launch log (launch-failure diagnosis): <game>/port/log.txt is created before the game activity exists, with the
 * device, storage and game folder report. The game activity (Java) and native main() append to the same file, one
 * line per stage, so the last line in log.txt is the last stage that was reached even when the process dies with
 * no crash report. Each run starts a new log.txt. Implemented in start_log.c. */
#ifndef PORT_START_LOG_H
#define PORT_START_LOG_H

/* Append to the log LaunchLog.boot (Java) created, path in <files>/log_path.txt. */
void ll_attach(const char *files_dir, const char *fallback_dir);
/* Creates a new log.txt in the game folder and writes the device / folder report. */
void ll_begin(const char *folder);
/* One "[start] ..." line appended to log.txt (opened, written and closed per line: nothing is buffered). */
void ll_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
