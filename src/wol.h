/*
 * PCStream-PS3 v1.10 (session 13) - Wake-on-LAN.
 *
 * wol_send() builds the standard 102-byte magic packet
 * (6 x 0xFF, then the target MAC repeated 16 times) and sends
 * it as a UDP broadcast to port 9 - both to the limited
 * broadcast address 255.255.255.255 and to the subnet
 * broadcast 192.168.1.255 (some routers/NICs only honor one
 * of them) - 3 rounds, 100 ms apart. Fire-and-forget: returns
 * 0 when the packets were handed to the network stack, -1 on
 * a bad MAC string or a socket failure. Whether the PC
 * actually wakes is the PC's business (its NIC must have
 * Wake-on-LAN enabled); callers that care poll the host
 * afterwards (see session_host_reachable()).
 */
#ifndef WOL_H
#define WOL_H

int wol_send(const char *mac_str);

#endif
