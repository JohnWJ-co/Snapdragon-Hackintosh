#!/usr/bin/env python3
"""Compare the Thunderbolt IOService tree with System Information and report counts only."""
import argparse
import json
from pathlib import Path
import plistlib
import subprocess
import uuid
from xml.parsers.expat import ExpatError


def children(node):
    return node.get('IORegistryEntryChildren', [])


def walk(nodes):
    for node in nodes:
        yield node
        yield from walk(children(node))


def number(value):
    if type(value) is int:
        return value
    if isinstance(value, str):
        return int(value, 16 if value.lower().startswith('0x') else 10)
    raise ValueError('Missing numeric field')


def identity(node, report=False):
    uid = number(node['switch_uid_key' if report else 'UID'])
    route = number(node['route_string_key' if report else 'Route String'])
    if not 0 < uid < (1 << 64) - 1 or not 0 <= route < 1 << 56:
        raise ValueError('Invalid UID or route')
    return uid, route


def report_switches(items):
    for item in items:
        if 'services_title' in item:
            raise ValueError('Downstream switches cannot contain cross-domain services')
        yield identity(item, True)
        yield from report_switches(item.get('_items', []))


def checked_uuid(value):
    if not isinstance(value, str):
        raise ValueError('Missing domain or service UUID')
    result = uuid.UUID(value)
    if result.int in (0, (1 << 128) - 1):
        raise ValueError('Invalid domain or service UUID')
    return result


def peer_identity(node, report=False):
    # A direct network peer has a domain UUID instead of a switch UID and route.
    if report:
        if any(k in node for k in ('switch_uid_key', 'route_string_key', '_items')):
            raise ValueError('Unexpected switch fields on a cross-domain peer')
        services = node.get('services_title')
        if not isinstance(services, list) or len(services) != 1 or services[0].get('_name') != 'service_ip':
            raise ValueError('Expected one IP service per peer in System Information')
        display_name = node.get('_name')
        if not isinstance(display_name, str) or not display_name.strip():
            raise ValueError('Missing peer display name')
        if display_name != node.get('device_name_key') and node.get('vendor_name_key') != 'Apple Inc.':
            raise ValueError('Inconsistent peer device name')
    else:
        services = [s for s in children(node) if s['IOObjectClass'] == 'IOThunderboltXDomainService']
        if (len(services) != 1 or services[0].get('Service Key') != 'network' or
                services[0].get('Service Key Value') != int.from_bytes(b'network', 'little')):
            raise ValueError('Expected one network service per cross-domain link')
    service = services[0]
    domain = checked_uuid(node.get('domain_uuid_key' if report else 'Domain UUID'))
    service_id = checked_uuid(service.get('service_uuid_key' if report else 'Service UUID'))
    protocol = tuple(number(service.get('protocol_' + k.lower() + '_key' if report else 'Protocol ' + k))
                     for k in ('ID', 'Version', 'Revision'))
    names = tuple(node.get(k.lower() + '_name_key' if report else k + ' Name') for k in ('Vendor', 'Device'))
    ids = tuple(number(node.get(k.lower() + '_id_key' if report else k + ' ID')) for k in ('Vendor', 'Device'))
    if (domain == service_id or protocol[0] != 1 or not all(0 <= p <= 0xffffffff for p in protocol) or
            not all(isinstance(name, str) and name.strip() for name in names) or not all(0 < i < 0xffff for i in ids)):
        raise ValueError('Invalid peer or IP protocol fields')
    return domain, (service_id, protocol, names, ids)


def direct_peers(controller, by_number, active):
    peers = {}
    sockets = set()
    for port in by_number.values():
        for node in children(port):
            if node['IOObjectClass'] != 'IOThunderboltXDomainLink':
                continue
            if port['Adapter Type'] != 1 or port.get('Lane') != 1:
                raise ValueError('Cross-domain link is on the wrong lane')
            socket = number(port['Socket ID'])
            if socket in active or socket in sockets:
                raise ValueError('Conflicting use of a physical socket')
            # Check both lanes independently. The reported link status 0x2 does not establish width.
            pair = by_number.get(port.get('Dual-Link Port'))
            if (not pair or pair.get('Lane') != 2 or port.get('Current Link Width') != 2 or
                    pair.get('Current Link Width') != 2 or number(port.get('Current Link Speed')) <= 0 or
                    port['Current Link Speed'] != pair.get('Current Link Speed')):
                raise ValueError('Missing or inconsistent dual-lane link information')
            domain, info = peer_identity(node)
            if domain in peers:
                raise ValueError('Duplicate cross-domain peer')
            peers[domain] = info
            sockets.add(socket)
    classes = [node['IOObjectClass'] for node in walk(children(controller))]
    for kind in ('IOThunderboltXDomainLink', 'IOThunderboltXDomainService'):
        if classes.count(kind) != len(peers):
            raise ValueError('Unmatched cross-domain link or service')
    return peers, sockets


def connected_sockets(root, switches):
    # The low route byte selects the root egress port. Both lanes share one socket.
    by_route = {identity(s)[1]: s for s in switches}
    active = set()
    for route, node in by_route.items():
        if not route:
            continue
        depth = (route.bit_length() + 7) // 8
        offset = 8 * (depth - 1)
        parent = by_route.get(route & ((1 << offset) - 1))
        hop = route >> offset
        if not parent or not 1 <= hop <= 63:
            raise ValueError('Missing parent switch or invalid egress port')
        lanes = [p for p in children(parent) if p['IOObjectClass'] == 'IOThunderboltPort'
                 and p['Adapter Type'] == 1 and number(p['Port Number']) == hop]
        if len(lanes) != 1:
            raise ValueError('Downstream route and attachment port disagree')
        up_ports = [p for p in children(lanes[0]) if p['IOObjectClass'] == 'IOThunderboltPort'
                    and p.get('Adapter Type') == 1 and number(p['Port Number']) == number(node['Upstream Port Number'])]
        attached = (node in children(lanes[0])) or any(node in children(p) for p in up_ports)
        if not attached:
            raise ValueError('Downstream route and attachment port disagree')
        if parent is root:
            active.add(number(lanes[0]['Socket ID']))
    return active


def compare(tree, report):
    if len(report) != 1 or report[0].get('_dataType') != 'SPThunderboltDataType':
        raise ValueError('Missing Thunderbolt report')
    buses = report[0]['_items']
    if not tree and buses == [{'Thunderbolt': 'no_hardware'}]:
        return {'state': 'no_hardware', 'buses': 0, 'devices': 0, 'peers': 0}
    if not tree or len(tree) != len(buses):
        raise ValueError('Controller and bus counts differ')
    observed = {}
    remote_domains = set()
    count = 0
    for controller in tree:
        if not controller['IOObjectClass'].startswith('IOThunderboltController'):
            raise ValueError('Unexpected controller type')
        domains = [checked_uuid(n['Domain UUID']) for n in children(controller)
                   if n['IOObjectClass'] == 'IOThunderboltLocalNode']
        if len(domains) != 1 or not domains[0].int or domains[0] in observed:
            raise ValueError('Missing or duplicate local domain')
        switches = [n for n in walk(children(controller)) if n['IOObjectClass'].startswith('IOThunderboltSwitch')]
        roots = [n for n in switches if number(n['Route String']) == 0]
        if len(roots) != 1:
            raise ValueError('Expected a single root router')
        root = roots[0]
        upstream = number(root['Upstream Port Number'])
        host = [n for n in children(controller) if n['IOObjectClass'] == 'IOThunderboltPort'
                and n['Adapter Type'] == 2 and n['Port Number'] == upstream and root in children(n)]
        if len(host) != 1:
            raise ValueError('Incorrect host interface attachment for the root router')
        ports = [n for n in children(root) if n['IOObjectClass'] == 'IOThunderboltPort']
        numbers = [n['Port Number'] for n in ports] + [upstream]
        if (not 1 <= root['Max Port Number'] <= 63 or len(numbers) != len(set(numbers)) or
                not all(0 < n <= root['Max Port Number'] for n in numbers)):
            raise ValueError('Duplicate or out-of-range adapter number')
        by_number = {p['Port Number']: p for p in ports}
        for p in ports:
            if p['Adapter Type'] != 1:
                continue
            if 'Socket ID' not in p:
                raise ValueError('Missing socket for physical lane')
            if 'Dual-Link Port' in p:
                pair = by_number.get(p['Dual-Link Port'])
                if (not pair or pair is p or pair['Adapter Type'] != 1 or
                        pair.get('Dual-Link Port') != p['Port Number'] or pair.get('Socket ID') != p['Socket ID']):
                    raise ValueError('Inconsistent lane pairing or socket number')
        sockets = {number(n['Socket ID']) for n in ports if n['Adapter Type'] == 1 and 'Socket ID' in n}
        if not sockets:
            raise ValueError('No physical sockets found')
        ids = [identity(n) for n in switches]
        if len({r for _, r in ids}) != len(ids) or len({u for u, _ in ids}) != len(ids):
            raise ValueError('Duplicate route or UID in domain')
        active = connected_sockets(root, switches)
        peers, peer_sockets = direct_peers(controller, by_number, active)
        if remote_domains.intersection(peers):
            raise ValueError('Multiple controllers report the same peer')
        remote_domains.update(peers)
        observed[domains[0]] = (identity(root), sorted(ids), sockets, active, peers, peer_sockets)
        count += len(ids) - 1
    if remote_domains.intersection(observed):
        raise ValueError('Peer domain conflicts with a local domain')
    for bus in buses:
        domain = checked_uuid(bus['domain_uuid_key'])
        if domain not in observed:
            raise ValueError('Unknown domain in System Information')
        root, ids, sockets, active, peers, peer_sockets = observed.pop(domain)
        downstream = []
        for item in bus.get('_items', []):
            if 'services_title' in item or ('switch_uid_key' not in item and 'route_string_key' not in item):
                peer, info = peer_identity(item, True)
                if peers.pop(peer, None) != info:
                    raise ValueError('Reported peer or service differs from IORegistry')
            else:
                downstream.append(item)
        if peers:
            raise ValueError('Missing peer in System Information')
        if identity(bus, True) != root or sorted([root, *report_switches(downstream)]) != ids:
            raise ValueError('Reported UID, route or downstream device differs from IORegistry')
        plugs = [v for k, v in bus.items() if k.startswith('receptacle_') and k.endswith('_tag')]
        if len(plugs) != len(sockets) or {number(x['receptacle_id_key']) for x in plugs} != sockets:
            raise ValueError('Reported sockets differ from IORegistry')
        connected = {number(x['receptacle_id_key']) for x in plugs
                     if x['receptacle_status_key'] != 'receptacle_no_devices_connected'}
        if connected != active | peer_sockets:
            raise ValueError('Connection status does not match the occupied sockets')
        for plug in plugs:
            if number(plug['receptacle_id_key']) not in peer_sockets:
                continue
            if plug['receptacle_status_key'] != 'receptacle_connected' or number(plug.get('link_status_key')) != 0x2:
                raise ValueError('Reported peer link status differs from the physical link')
    state = 'devices' if count else 'peers' if remote_domains else 'empty_buses'
    return {'state': state, 'buses': len(tree), 'devices': count, 'peers': len(remote_domains)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ssh', help='Run the read-only queries on an SSH host (default: local Mac)')
    parser.add_argument('--key', type=Path, help='SSH identity file')
    parser.add_argument('--require-device', action='store_true', help='Require a downstream router, excluding peers')
    parser.add_argument('--require-peer', action='store_true', help='Require a direct cross-domain IP service')
    parser.add_argument('--replay', type=Path, nargs=2, metavar=('IOREG', 'SP'),
                        help='Read saved ioreg and system_profiler property lists instead of querying a Mac')
    a = parser.parse_args()
    prefix = []
    if a.ssh:
        prefix = ['ssh', '-oBatchMode=yes', '-oConnectTimeout=5']
        if a.key:
            prefix.extend(['-i', str(a.key)])
        prefix.extend(['--', a.ssh])
    try:
        if a.replay:
            raw, sp = (f.read_bytes() for f in a.replay)
        else:
            raw = subprocess.check_output(
                prefix + ['ioreg', '-a', '-r', '-l', '-w0', '-c', 'IOThunderboltController'],
                stderr=subprocess.DEVNULL, timeout=30)
            sp = subprocess.check_output(
                prefix + ['system_profiler', '-xml', 'SPThunderboltDataType'],
                stderr=subprocess.DEVNULL, timeout=45)
        result = compare(plistlib.loads(raw) if raw.strip() else [], plistlib.loads(sp))
    except (ValueError, AttributeError, TypeError, KeyError, OSError, ExpatError,
            subprocess.SubprocessError, plistlib.InvalidFileException):
        # Parsing and SSH errors can contain device identifiers or host names.
        parser.exit(1, 'Could not verify the Thunderbolt device tree, peers and System Information report.\n')
    print(json.dumps(result))
    if not result['buses'] or (a.require_device and not result['devices']) or (a.require_peer and not result['peers']):
        return 2
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
