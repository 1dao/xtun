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
            (current.host && current.index == d->uplink && current.gateway == d->gateway &&
             !mac_route(d->uplink, d->gateway, 1, &host, 0)))
            fprintf(stderr, "route cleanup failed: endpoint: %s\n", strerror(errno));
        d->endpoint = 0;
    }
}

static int mac_full_routes(XtDevice *d, const XtConfig *c, char error[256]) {
    const char *step = "endpoint lookup";
    MacPath before, after;
    if (!mac_lookup(c->endpoint_address, &before)) goto fail;
    if (before.index == d->index) { errno = ELOOP; goto fail; }
    /* Existing host routes and directly attached networks already take
       precedence over /1. Verify the actual path again after both adds. */
    if (!before.host && before.gateway) {
        XtRoute host = {c->endpoint_address, UINT32_MAX, 32};
        step = "endpoint bypass";
        if (!mac_route(before.index, before.gateway, 1, &host, 1)) goto fail;
        d->endpoint = c->endpoint_address;
        d->gateway = before.gateway;
        d->uplink = before.index;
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
        (before.gateway && !after.host)) { errno = ELOOP; goto fail; }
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
