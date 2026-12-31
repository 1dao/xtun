/* Keep the routing transaction independent of the Darwin socket transport. */
static void mac_remove_routes(XtDevice *d) {
    if (d->dns_store) {
        CFRelease(d->dns_store);
        d->dns_store = NULL;
    }
    while (d->route_count) {
        XtRoute *route = &d->routes[--d->route_count];
        if (!route_change(d, route, 0))
            fprintf(stderr, "route cleanup failed: %s\n", strerror(errno));
    }
    if (d->endpoint) {
        XtRoute host = {d->endpoint, UINT32_MAX, 32};
        MacPath current;
        if (!mac_lookup(d->endpoint, &current) ||
            (current.host && !current.cloned && current.index == d->uplink && current.gateway == d->gateway &&
             !mac_route(d->uplink, d->gateway, 1, &host, 0)))
            fprintf(stderr, "route cleanup failed: endpoint: %s\n", strerror(errno));
        d->endpoint = 0;
    }
}

static int mac_full_routes(XtDevice *d, const XtConfig *c, char error[256]) {
    const char *step = "endpoint lookup";
    MacPath before, after;
    if (!mac_lookup(c->endpoint_address, &before)) goto fail;
    if (before.index == d->index) {
        snprintf(error, 256, "endpoint lookup: server already routed through %s", d->name);
        return 0;
    }
    /* Darwin RTM_GET reports protocol-cloned /32s as host routes. Those
       clones are deleted when a more-specific /1 is added, so pin a static
       host route whenever the endpoint is reached through a gateway.
       Directly attached networks already take precedence over /1. */
    if (before.gateway) {
        XtRoute host = {c->endpoint_address, UINT32_MAX, 32};
        step = "endpoint bypass";
        if (!mac_route(before.index, before.gateway, 1, &host, 1)) {
            MacPath current;
            if (errno != EEXIST) goto fail;
            if (!mac_lookup(c->endpoint_address, &current)) goto fail;
            if (current.index != before.index || current.gateway != before.gateway ||
                !current.host || current.cloned) {
                snprintf(error, 256, "endpoint bypass: conflicting route (ifindex=%d host=%d cloned=%d)",
                         current.index, current.host, current.cloned);
                return 0;
            }
        } else {
            d->endpoint = c->endpoint_address;
            d->gateway = before.gateway;
            d->uplink = before.index;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        XtRoute half = {i << 31, 0x80000000u, 1};
        step = i ? "128.0.0.0/1" : "0.0.0.0/1";
        if (!route_change(d, &half, 1)) goto fail;
        d->routes[d->route_count++] = half;
    }
    step = "endpoint verification";
    if (!mac_lookup(c->endpoint_address, &after)) goto fail;
    if (after.index != before.index || after.gateway != before.gateway ||
        (before.gateway && !after.host)) {
        snprintf(error, 256, "endpoint verification: ifindex=%d->%d utun=%d gateway_changed=%d host=%d cloned=%d",
                 before.index, after.index, d->index, after.gateway != before.gateway, after.host, after.cloned);
        mac_remove_routes(d);
        return 0;
    }
    if (c->dns_address) {
        step = "DNS route verification";
        if (!mac_lookup(c->dns_address, &after)) goto fail;
        if (after.index != d->index) { errno = ENETUNREACH; goto fail; }
        step = "DNS setup";
        if (!mac_dns(d, c->dns_address)) { errno = EIO; goto fail; }
    }
    return 1;
fail:
    snprintf(error, 256, "%s: %s", step, strerror(errno));
    mac_remove_routes(d);
    return 0;
}
