#ifndef WAA_NETDIAG_H
#define WAA_NETDIAG_H

/* Address ownership and AA offer boundaries come from the coordinator. */
void netdiag_address(const char *address, unsigned aa_port);
void netdiag_session(int active);
void netdiag_drain(void);
/* A complete bounded line, timestamp and newline included. */
int netdiag_write(const char *line);

#endif
