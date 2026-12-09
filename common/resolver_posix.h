#pragma once
// Host name resolution without glibc NSS.
// A fully static glibc binary still dlopen()s the *system's* NSS modules for getaddrinfo/getpwuid,
// which crashes on distributions with a different glibc version. So the agent resolves names itself:
// numeric address -> /etc/hosts -> DNS (nameservers from /etc/resolv.conf, UDP with TCP fallback).
#include <string>

namespace rc {
// Returns an IPv4/IPv6 literal for `host`. Results are cached; a stale entry is reused if DNS fails.
bool ResolveHostNoNss(const std::string& host, std::string& ip, std::string& err);
} // namespace rc
