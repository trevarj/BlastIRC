#!/usr/bin/env python3
import asyncio
from contextlib import contextmanager
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from dbus_next import DBusError, Variant
from dbus_next.aio import MessageBus
from dbus_next.constants import MessageType, NameFlag, PropertyAccess, RequestNameReply
from dbus_next.service import ServiceInterface, dbus_property, method

ROOT = '/org/freedesktop/secrets'
COLLECTION = ROOT + '/collection/blastirc_test'
SESSION = ROOT + '/session/fixture'
PROMPT = ROOT + '/prompt/never_completes'
LOCKED_ITEM = COLLECTION + '/locked'
LOCKED_REF = 'identity-password:00000000-0000-4000-8000-000000000001'
STALLED_REF = 'identity-password:00000000-0000-4000-8000-000000000002'


class Item(ServiceInterface):
    def __init__(self, path, properties, value):
        super().__init__('org.freedesktop.Secret.Item')
        self.path, self.properties, self.value = path, properties, value

    @dbus_property(access=PropertyAccess.READ)
    def Locked(self) -> 'b':
        return False

    @dbus_property(access=PropertyAccess.READ)
    def Attributes(self) -> 'a{ss}':
        return self.properties['org.freedesktop.Secret.Item.Attributes'].value

    @dbus_property(access=PropertyAccess.READ)
    def Label(self) -> 's':
        return self.properties['org.freedesktop.Secret.Item.Label'].value

    @dbus_property(access=PropertyAccess.READ)
    def Created(self) -> 't':
        return 0

    @dbus_property(access=PropertyAccess.READ)
    def Modified(self) -> 't':
        return 0

    @method()
    def GetSecret(self, session: 'o') -> '(oayays)':
        return [session, b'', self.value[2], self.value[3]]


class Collection(ServiceInterface):
    def __init__(self, bus, items):
        super().__init__('org.freedesktop.Secret.Collection')
        self.bus, self.items = bus, items

    @dbus_property(access=PropertyAccess.READ)
    def Locked(self) -> 'b':
        return False

    @dbus_property(access=PropertyAccess.READ)
    def Label(self) -> 's':
        return 'BlastIRC test only'

    @dbus_property(access=PropertyAccess.READ)
    def Items(self) -> 'ao':
        return list(self.items)

    @dbus_property(access=PropertyAccess.READ)
    def Created(self) -> 't':
        return 0

    @dbus_property(access=PropertyAccess.READ)
    def Modified(self) -> 't':
        return 0

    @method()
    def CreateItem(self, properties: 'a{sv}', value: '(oayays)', replace: 'b') -> 'oo':
        if value[2] == b'deny-keyring-write-for-test':
            raise DBusError('org.freedesktop.DBus.Error.AccessDenied', 'fixture rejects write')
        path = f'{COLLECTION}/{len(self.items) + 1}'
        item = self.items[path] = Item(path, properties, value)
        self.bus.export(path, item)
        return [path, '/']


class Prompt(ServiceInterface):
    def __init__(self):
        super().__init__('org.freedesktop.Secret.Prompt')

    @method()
    def Prompt(self, window_id: 's'):
        # A broken service can acknowledge both calls without ever emitting Completed.
        pass

    @method()
    def Dismiss(self):
        pass


class SecretService(ServiceInterface):
    def __init__(self, bus):
        super().__init__('org.freedesktop.Secret.Service')
        self.items = {}
        collection = Collection(bus, self.items)
        bus.export(COLLECTION, collection)
        bus.export(ROOT + '/aliases/default', collection)
        bus.export(PROMPT, Prompt())

    @dbus_property(access=PropertyAccess.READ)
    def Collections(self) -> 'ao':
        return [COLLECTION]

    @method()
    def OpenSession(self, algorithm: 's', _input: 'v') -> 'vo':
        if algorithm != 'plain':
            raise DBusError('org.freedesktop.DBus.Error.NotSupported', 'fixture only supports plain')
        return [Variant('s', ''), SESSION]

    @method()
    def SearchItems(self, attributes: 'a{ss}') -> 'aoao':
        if attributes.get('reference') == LOCKED_REF:
            return [[], [LOCKED_ITEM]]
        return [[path for path, item in self.items.items()
                 if all(item.Attributes.get(k) == v for k, v in attributes.items())], []]

    @method()
    def Unlock(self, paths: 'ao') -> 'aoo':
        if LOCKED_ITEM in paths:
            return [[], PROMPT]
        return [paths, '/']

    @method()
    def GetSecrets(self, paths: 'ao', session: 'o') -> 'a{o(oayays)}':
        return {path: [session, b'', self.items[path].value[2], self.items[path].value[3]]
                for path in paths if path in self.items}

    @method()
    def ReadAlias(self, alias: 's') -> 'o':
        return COLLECTION if alias == 'default' else '/'


@contextmanager
def fake_keyring(address=None, stalled_lookup=None):
    with tempfile.TemporaryDirectory(prefix='blastirc-keyring-') as temporary:
        daemon = None
        if address is None:
            config = Path(temporary) / 'bus.conf'
            config.write_text('<busconfig><type>session</type><listen>unix:tmpdir=' + temporary +
                              '</listen><auth>EXTERNAL</auth><policy context="default">'
                              '<allow own="*"/><allow send_destination="*"/>'
                              '<allow receive_sender="*"/></policy></busconfig>')
            daemon = subprocess.Popen(['dbus-daemon', '--config-file', str(config), '--nofork',
                                       '--print-address=1'], stdout=subprocess.PIPE, text=True)
            address = daemon.stdout.readline().strip()
        loop = asyncio.new_event_loop()
        worker = threading.Thread(target=loop.run_forever)
        worker.start()
        bus = None

        async def start():
            bus = await MessageBus(bus_address=address).connect()
            bus.export(ROOT, SecretService(bus))

            def stall_calls(message):
                if message.message_type != MessageType.METHOD_CALL:
                    return False
                if (message.interface == 'org.freedesktop.Secret.Collection'
                        and message.member == 'CreateItem'
                        and message.body[1][2] == b'stall-keyring-write-for-test'):
                    return True  # Leave the call unanswered.
                if (message.interface == 'org.freedesktop.Secret.Service'
                        and message.member == 'SearchItems'
                        and message.body[0].get('reference') == STALLED_REF):
                    if stalled_lookup is not None:
                        stalled_lookup.touch()
                    return True
                return False

            bus.add_message_handler(stall_calls)
            owner = await bus.request_name('org.freedesktop.secrets', NameFlag.DO_NOT_QUEUE)
            if owner != RequestNameReply.PRIMARY_OWNER:
                bus.disconnect()
                raise RuntimeError('private bus already has a Secret Service')
            return bus

        async def stop():
            bus.disconnect()
            try:
                await bus.wait_for_disconnect()
            except EOFError:
                if daemon is not None:
                    raise

        try:
            if not address.startswith('unix:'):
                raise RuntimeError('fixture requires a private Unix D-Bus')
            bus = asyncio.run_coroutine_threadsafe(start(), loop).result(timeout=5)
            yield address
        finally:
            try:
                if bus:
                    asyncio.run_coroutine_threadsafe(stop(), loop).result(timeout=5)
            finally:
                loop.call_soon_threadsafe(loop.stop)
                worker.join(timeout=5)
                loop.close()
                if daemon is not None:
                    daemon.terminate()
                    daemon.wait(timeout=5)
                    daemon.stdout.close()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='blastirc-keyring-lookup-') as temporary:
        stalled_lookup = Path(temporary) / 'stalled'
        with fake_keyring(stalled_lookup=stalled_lookup) as address:
            raise SystemExit(subprocess.call(sys.argv[1:], env=os.environ | {
                'DBUS_SESSION_BUS_ADDRESS': address,
                'BLASTIRC_TEST_KEYRING_STALLED': str(stalled_lookup)}))
