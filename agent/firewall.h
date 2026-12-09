#pragma once
// Lets connections to rc-agent through this machine's own firewall, so the user doesn't have to.
//   Windows: an inbound rule for this rc-agent.exe on all network types. Added before listening, so Windows does not ask
//            the user; it needs administrator rights, so a UAC prompt appears once when rc-agent is not elevated. The
//            rule stays and is reused next time; it admits connections only while rc-agent runs.
//   Linux:   temporary rules for the ports actually used, in firewalld (runtime only) or iptables (which also covers ufw),
//            removed when rc-agent stops. Needs root or passwordless sudo; otherwise it prints the command to run.
// Firewalls outside this machine (the router, a cloud provider's security group) still need the port opened there.

namespace rc {

// Call before listening on all interfaces. Returns false if Windows may still ask the user (or block). Linux: no-op.
bool FirewallAllowProgram();
// Call after listening, with the ports actually used (udpPort 0 = none). Windows: no-op.
void FirewallAllowPorts(int tcpPort, int udpPort);
// Removes the temporary rules (Linux). Safe to call more than once, from any thread.
void FirewallCleanup();

} // namespace rc
