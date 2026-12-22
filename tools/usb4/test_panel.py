"""Offline tests for the Thunderbolt panel checker using synthetic property lists."""
from copy import deepcopy
import io
from pathlib import Path
import plistlib
import sys
import unittest
from unittest.mock import patch
import uuid

from check_panel import compare, main


class PanelTests(unittest.TestCase):
    def setUp(self):
        domain = str(uuid.UUID(int=1))
        self.lane = dict(IOObjectClass='IOThunderboltPort', **{'Adapter Type': 1, 'Port Number': 1, 'Socket ID': '1'})
        self.root = {'IOObjectClass': 'IOThunderboltSwitchUSB4', 'UID': 1, 'Route String': 0,
                     'Max Port Number': 2, 'Upstream Port Number': 2, 'IORegistryEntryChildren': [self.lane]}
        self.tree = [{'IOObjectClass': 'IOThunderboltController', 'IORegistryEntryChildren': [
            {'IOObjectClass': 'IOThunderboltLocalNode', 'Domain UUID': domain},
            {'IOObjectClass': 'IOThunderboltPort', 'Adapter Type': 2, 'Port Number': 2,
             'IORegistryEntryChildren': [self.root]}]}]
        self.port = {'receptacle_id_key': '1', 'receptacle_status_key': 'receptacle_no_devices_connected'}
        self.bus = dict(switch_uid_key='0x1', route_string_key='0', domain_uuid_key=domain, receptacle_1_tag=self.port)
        self.sp = [{'_dataType': 'SPThunderboltDataType', '_items': [self.bus]}]

    def test_empty_bus(self):
        self.assertEqual(compare(self.tree, self.sp)['state'], 'empty_buses')
        self.root['UID'] = 2
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_no_hardware(self):
        self.sp[0]['_items'] = [{'Thunderbolt': 'no_hardware'}]
        self.assertEqual(compare([], self.sp)['state'], 'no_hardware')
        with self.assertRaises((KeyError, ValueError)):
            compare(self.tree, self.sp)

    def test_downstream(self):
        self.lane['IORegistryEntryChildren'] = [{'IOObjectClass': 'IOThunderboltSwitchUSB4', 'UID': 2, 'Route String': 1}]
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)
        self.bus['_items'] = [{'switch_uid_key': '0x2', 'route_string_key': '1'}]
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)
        self.port['receptacle_status_key'] = 'connected'
        self.assertEqual(compare(self.tree, self.sp)['devices'], 1)
        self.bus['_items'][0]['route_string_key'] = '2'
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_wrong_socket_or_domain(self):
        self.port['receptacle_id_key'] = '3'
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_wrong_route_with_matching_report(self):
        self.lane['IORegistryEntryChildren'] = [{'IOObjectClass': 'IOThunderboltSwitchUSB4', 'UID': 2, 'Route String': 3}]
        self.bus['_items'] = [{'switch_uid_key': '0x2', 'route_string_key': '3'}]
        self.port['receptacle_status_key'] = 'connected'
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_unpaired(self):
        self.lane['Dual-Link Port'] = 1
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_wrong_domain(self):
        self.port['receptacle_id_key'] = '1'
        self.bus['domain_uuid_key'] = str(uuid.UUID(int=42))
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def add_peer(self):
        domain, service = str(uuid.UUID(int=2)), str(uuid.UUID(int=3))
        self.service = {'IOObjectClass': 'IOThunderboltXDomainService', 'Service Key': 'network',
                        'Service Key Value': int.from_bytes(b'network', 'little'), 'Service UUID': service,
                        'Protocol ID': 1, 'Protocol Version': 1, 'Protocol Revision': 1}
        self.peer = {'IOObjectClass': 'IOThunderboltXDomainLink', 'Domain UUID': domain,
                     'Device Name': 'Peer', 'Vendor Name': 'Example', 'Device ID': 21, 'Vendor ID': 22,
                     'IORegistryEntryChildren': [self.service]}
        self.lane.update({'Lane': 1, 'Current Link Width': 2, 'Current Link Speed': 8, 'Dual-Link Port': 3,
                          'IORegistryEntryChildren': [self.peer]})
        self.other = {'IOObjectClass': 'IOThunderboltPort', 'Port Number': 3, 'Adapter Type': 1,
                      'Lane': 2, 'Current Link Width': 2, 'Current Link Speed': 8, 'Dual-Link Port': 1, 'Socket ID': '1'}
        self.root['Max Port Number'] = 3
        self.root['IORegistryEntryChildren'].append(self.other)
        self.port.update(receptacle_status_key='receptacle_connected', link_status_key='0x2')
        self.ip = dict(_name='service_ip', service_uuid_key=service, protocol_id_key=1,
                       protocol_revision_key=1, protocol_version_key=1)
        self.item = dict(_name='Peer', domain_uuid_key=domain, device_name_key='Peer', vendor_name_key='Example',
                         device_id_key='0x15', vendor_id_key='0x16', services_title=[self.ip])
        self.bus['_items'] = [self.item]

    def test_three_bus_peer_replay(self):
        # Use distinct synthetic domains and report the buses in a different order.
        for bus_id in (4, 5):
            controller, root, bus = deepcopy((self.tree[0], self.root, self.bus))
            domain = str(uuid.UUID(int=bus_id))
            controller['IORegistryEntryChildren'][0]['Domain UUID'] = domain
            root['UID'] = bus_id
            bus.update(switch_uid_key=hex(bus_id), domain_uuid_key=domain)
            self.tree.append(controller)
            self.sp[0]['_items'].insert(0, bus)
        self.add_peer()
        for fmt in (plistlib.FMT_XML, plistlib.FMT_BINARY):
            with self.subTest(fmt=fmt):
                tree = plistlib.loads(plistlib.dumps(self.tree, fmt=fmt))
                report = plistlib.loads(plistlib.dumps(self.sp, fmt=fmt))
                self.assertEqual(compare(tree, report), dict(state='peers', buses=3, devices=0, peers=1))

    def test_invalid_replay(self):
        invalid = b'<?xml version="1.0"?><plist><string>synthetic-id'
        with patch.object(sys, 'argv', ['check_panel', '--replay', 'tree', 'report']), \
             patch.object(Path, 'read_bytes', side_effect=[invalid, plistlib.dumps(self.sp)]), \
             patch.object(sys, 'stderr', io.StringIO()) as err, self.assertRaises(SystemExit) as exit_info:
            main()
        self.assertEqual(exit_info.exception.code, 1)
        self.assertNotIn('synthetic-id', err.getvalue())

    def test_peer_only(self):
        self.add_peer()
        self.assertEqual(compare(self.tree, self.sp), dict(state='peers', buses=1, devices=0, peers=1))
        for options, status in [(['--require-peer'], 0), (['--require-device'], 2),
                                (['--require-peer', '--require-device'], 2)]:
            with patch.object(sys, 'argv', ['check_panel', '--replay', 'tree', 'report', *options]), \
                 patch.object(Path, 'read_bytes', side_effect=[plistlib.dumps(self.tree), plistlib.dumps(self.sp)]), \
                 patch.object(sys, 'stdout', io.StringIO()) as out:
                self.assertEqual(main(), status)
                self.assertNotIn(self.peer['Domain UUID'], out.getvalue())
                self.assertNotIn(self.service['Service UUID'], out.getvalue())

    def test_peer_wrong_data(self):
        self.add_peer()
        for node, key, value in [
            (self.item, 'services_title', []), (self.item, 'services_title', [self.ip, self.ip]),
            (self.item, 'switch_uid_key', '0x1'), (self.item, 'route_string_key', '1'),
            (self.item, 'vendor_id_key', '0x17'), (self.item, 'device_name_key', 'Other'),
            (self.item, 'domain_uuid_key', str(uuid.UUID(int=5))), (self.ip, '_name', 'unrelated'),
            (self.ip, 'service_uuid_key', str(uuid.UUID(int=5))), (self.ip, 'protocol_id_key', 2),
            (self.ip, 'protocol_revision_key', 2), (self.ip, 'protocol_version_key', 2),
            (self.service, 'Service Key', 'other'), (self.service, 'Service Key Value', 0),
            (self.service, 'Service UUID', str(uuid.UUID(int=0))), (self.peer, 'IORegistryEntryChildren', []),
            (self.lane, 'Lane', 2), (self.lane, 'Current Link Width', 1), (self.lane, 'Adapter Type', 2),
            (self.other, 'Lane', 1), (self.other, 'Current Link Width', 1), (self.other, 'Current Link Speed', 4),
            (self.port, 'receptacle_status_key', 'receptacle_no_devices_connected'),
            (self.port, 'link_status_key', '0x100'), (self.bus, '_items', []), (self.bus, '_items', [self.item] * 2),
        ]:
            with self.subTest(field=key), patch.dict(node, {key: value}), self.assertRaises(ValueError):
                compare(self.tree, self.sp)

    def test_peer_physical_placement(self):
        self.add_peer()
        self.tree[0]['IORegistryEntryChildren'].append(self.lane['IORegistryEntryChildren'].pop())
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_peer_local_domain_collision(self):
        self.add_peer()
        self.peer['Domain UUID'] = self.item['domain_uuid_key'] = self.bus['domain_uuid_key']
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_peer_and_switch(self):
        self.add_peer()
        self.root['Max Port Number'] = 4
        lane = {'IOObjectClass': 'IOThunderboltPort', 'Port Number': 4, 'Adapter Type': 1, 'Socket ID': '2',
                'IORegistryEntryChildren': [{'IOObjectClass': 'IOThunderboltSwitchUSB4', 'UID': 9, 'Route String': 4}]}
        self.root['IORegistryEntryChildren'].append(lane)
        self.bus['receptacle_2_tag'] = dict(receptacle_id_key='2', receptacle_status_key='connected')
        self.bus['_items'].append(dict(switch_uid_key='0x9', route_string_key='4'))
        self.assertEqual(compare(self.tree, self.sp), dict(state='devices', buses=1, devices=1, peers=1))
        lane['Socket ID'] = '1'
        del self.bus['receptacle_2_tag']
        with self.assertRaises(ValueError):
            compare(self.tree, self.sp)

    def test_peer_apple_friendly_name(self):
        self.add_peer()
        self.peer['Vendor Name'] = self.item['vendor_name_key'] = 'Apple Inc.'
        self.peer['Device Name'] = self.item['device_name_key'] = 'TestModel1,1'
        self.item['_name'] = 'Example Laptop'
        self.assertEqual(compare(self.tree, self.sp), dict(state='peers', buses=1, devices=0, peers=1))
        with patch.dict(self.item, {'device_name_key': 'OtherModel'}), self.assertRaises(ValueError):
            compare(self.tree, self.sp)
        with patch.dict(self.item, {'_name': ''}), self.assertRaises(ValueError):
            compare(self.tree, self.sp)
        with patch.dict(self.item, {'vendor_name_key': 'Example'}), patch.dict(self.peer, {'Vendor Name': 'Example'}), self.assertRaises(ValueError):
            compare(self.tree, self.sp)


if __name__ == '__main__':
    unittest.main()
