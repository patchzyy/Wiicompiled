import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time

try:
    import dbus
    import dbus.lowlevel as wire
    from dbus.mainloop.glib import DBusGMainLoop
    from gi.repository import GLib
except ImportError as error:
    print(f"Skipping Linux pairing test ({error})")
    sys.exit(77)

ADAPTER = "/org/bluez/hci0"
HOST = "00:12:34:FF:00:AB"
REMOTE = "00:1A:E9:80:01:02"
DEVICE = ADAPTER + "/dev_" + REMOTE.replace(":", "_")
ADAPTER_IFACE = "org.bluez.Adapter1"
DEVICE_IFACE = "org.bluez.Device1"
DBUS = "org.freedesktop.DBus"
BLUEZ = "org.bluez"
METHODS = {
    "GetManagedObjects": ("/", DBUS + ".ObjectManager", ""),
    "StartDiscovery": (ADAPTER, ADAPTER_IFACE, ""),
    "StopDiscovery": (ADAPTER, ADAPTER_IFACE, ""),
    "RemoveDevice": (ADAPTER, ADAPTER_IFACE, "o"),
    "Pair": (DEVICE, DEVICE_IFACE, ""),
    "Set": (DEVICE, DBUS + ".Properties", "ssv"),
    "Connect": (DEVICE, DEVICE_IFACE, ""),
}


def check(condition, detail):
    if not condition:
        raise AssertionError(detail)


class BlueZ:
    def __init__(self, case):
        self.case = case
        self.calls = []
        self.failure = None
        self.sessions = {"other"} if case == "shared" else set()
        self.owner = None
        self.abandoned = None
        self.polls = 0
        self.paired = case in ("saved", "stale", "remove-denied", "shared", "wake", "replaced")
        self.connected = False
        self.gone = False
        self.late = False
        self.started = None

    def objects(self):
        if self.case == "missing" or (self.case == "lost-adapter" and self.owner):
            return {}
        objects = {ADAPTER: {ADAPTER_IFACE: {"Address": HOST, "Powered": self.case != "off",
                                            "Discovering": bool(self.sessions)}}}
        if self.gone:
            return objects
        props = {"Adapter": dbus.ObjectPath(ADAPTER), "Address": REMOTE, "Name": "Nintendo RVL-CNT-01-TR",
                 "Connected": self.connected, "Paired": self.paired, "Trusted": False}
        if self.sessions and self.case != "saved":
            props["RSSI"] = dbus.Int16(-43)
        if self.case == "other-adapter":
            other = "/org/bluez/hci1"
            objects[other] = {ADAPTER_IFACE: {"Address": "12:34:56:78:90:AB", "Powered": True, "Discovering": True}}
            if self.owner:
                objects = dict(reversed(list(objects.items())))
            props["Adapter"] = dbus.ObjectPath(other)
            objects[DEVICE.replace(ADAPTER, other)] = {DEVICE_IFACE: props}
        else:
            objects[DEVICE] = {DEVICE_IFACE: props}
        return objects

    def handle(self, bus, message):
        if message.get_type() != wire.MESSAGE_TYPE_METHOD_CALL:
            return wire.HANDLER_RESULT_NOT_YET_HANDLED
        try:
            self.reply(bus, message)
        except Exception as error:
            self.failure = error
        return wire.HANDLER_RESULT_HANDLED

    def reply(self, bus, message):
        method = message.get_member()
        sender = message.get_sender()
        actual = message.get_path(), message.get_interface(), message.get_signature()
        check(METHODS.get(method) == actual, (method, actual))
        result = wire.MethodReturnMessage(message)

        def refuse(name):
            bus.send_message(wire.ErrorMessage(message, name, self.case))

        if method == "GetManagedObjects":
            if self.owner:
                self.polls += 1
                # end most inquiries after enough polls to catch duplicate work.
                if self.case == "cancel-poll" or (self.polls == 3 and self.case != "slow"):
                    self.child.send_signal(signal.SIGUSR1)
                if self.case == "race":
                    self.paired = True
                if self.case == "wake":
                    self.connected = self.polls == 1
                if self.case == "replaced":
                    self.gone = self.polls == 1
                if self.case == "slow" and self.polls == 1 and self.calls.count("StartDiscovery") == 1:
                    check(not self.late, "search did not continue after NoReply")
            result.append(self.objects(), signature="a{oa{sa{sv}}}")
            bus.send_message(result)
            return

        self.calls.append(method)
        if method == "StartDiscovery":
            if self.case == "denied":
                return refuse(DBUS + ".Error.AccessDenied")
            check(self.owner is None, self.sessions)
            check(sender != self.abandoned, "pending bond still owned by this connection")
            self.owner = sender
            self.polls = 0
            self.sessions.add(sender)
            if self.case == "busy":
                # adapter.c returns InProgress for an existing session of this sender.
                return refuse(BLUEZ + ".Error.InProgress")
            if self.case == "slow" and self.started:
                check(self.started == sender, "connection was lost after late reply")
                bus.send_message(result)
                return
            if self.case == "slow":
                self.started = sender

                def complete():
                    self.late = True
                    bus.send_message(result)
                    return False

                GLib.timeout_add(2700, complete)
                return
        else:
            check(sender == self.owner, (sender, self.owner))
            args = message.get_args_list()
            if method == "StopDiscovery":
                if self.case == "slow":
                    self.connected = False
                if self.case == "gone-after-pair":
                    self.gone = self.paired = False
                self.sessions.remove(sender)
                self.owner = None
            elif method == "RemoveDevice":
                check(args == [DEVICE] and self.paired, args)
                if self.case == "remove-denied":
                    return refuse(BLUEZ + ".Error.NotAuthorized")
                self.paired = False
            elif method == "Pair":
                check(not self.paired, "attempted to pair a saved remote")
                if self.case == "cancel-pair" and self.calls.count("Pair") == 1:
                    self.abandoned = sender
                    self.child.send_signal(signal.SIGUSR1)
                    return
                if self.case == "pair-denied":
                    return refuse("org.freedesktop.PolicyKit1.Error.NotAuthorized")
                if self.case == "vanish":
                    self.gone = True
                    return refuse(DBUS + ".Error.UnknownObject")
                # autopair.c handles the six bytes inside bluetoothd. Agent1 only returns strings.
                pin = bytes.fromhex(HOST.replace(":", ""))[::-1]
                expected = b"\xab\x00\xff\x34\x12\x00"
                if self.case == "temporary":
                    expected = bytes.fromhex(REMOTE.replace(":", ""))[::-1]
                if pin != expected:
                    return refuse(BLUEZ + ".Error.AuthenticationFailed")
                self.paired = True
            elif method == "Set":
                check(args[:2] == [DEVICE_IFACE, "Trusted"] and isinstance(args[2], dbus.Boolean)
                      and args[2].variant_level == 1 and args[2], args)
                if self.case == "trust-denied":
                    return refuse(DBUS + ".Error.AccessDenied")
                if self.case == "gone-after-pair" and self.calls.count("Set") == 1:
                    self.gone = True
                    return refuse(DBUS + ".Error.UnknownMethod")
            elif method == "Connect":
                if self.case == "cancel-connect":
                    self.child.send_signal(signal.SIGUSR1)
                    return
                self.connected = True
                if self.case == "connected":
                    return refuse(BLUEZ + ".Error.AlreadyConnected")
        bus.send_message(result)


def run(address, executable, case, calls, expected, modes=("manual",), before="110"):
    print(case, flush=True)
    fake = BlueZ(case)
    bus = dbus.bus.BusConnection(address)
    try:
        if case != "no-bluez":
            bus.request_name(BLUEZ)
            bus.add_message_filter(fake.handle)
        env = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=address)
        with subprocess.Popen([executable, *modes], env=env, stdout=subprocess.PIPE, text=True) as child:
            fake.child = child
            deadline = time.monotonic() + (14 if case == "slow" else 6)
            context = GLib.MainContext.default()
            try:
                while child.poll() is None:
                    context.iteration(False)
                    if fake.failure:
                        raise fake.failure
                    check(time.monotonic() < deadline, ("timeout", fake.calls))
                    time.sleep(0.005)
                output = child.stdout.read().splitlines()
                check(child.returncode == 0, child.returncode)
            finally:
                if child.poll() is None:
                    child.kill()
        check(fake.calls == calls.split(), (fake.calls, calls))
        check(fake.sessions == ({"other"} if case == "shared" else set()), fake.sessions)
        check(case != "slow" or fake.late, "missing late StartDiscovery reply")
        check(len(output) == len(modes) + 1 and len(modes) == len(expected) and output[0] == before, output)
        for actual, wanted in zip(output[1:], expected):
            flags, status = actual.split(" ", 1)
            check(flags == wanted[0] and (wanted[1] in status if wanted[1] else not status), (output, wanted))
    finally:
        bus.close()


def cases(address, executable):
    def test(*args, **kwargs):
        run(address, executable, *args, **kwargs)

    scan = "StartDiscovery StopDiscovery"
    pair = "StartDiscovery Pair StopDiscovery"
    success = "StartDiscovery Pair Set Connect StopDiscovery"
    # the fixture prints the connection count followed by pairing and power-off availability.
    connected = ("111", "connected")
    idle = ("011", "")
    refused = ("011", "permission")
    for case in ("no-bluez", "missing", "off"):
        test(case, "", [("000", "off or missing")], before="000")
    test("denied", "StartDiscovery", [("001", "permission")])
    test("pair-denied", pair, [refused])
    test("trust-denied", success, [("111", "Trust it")])
    test("saved", scan, [idle], before="111")
    test("shared", scan, [idle], before="111")
    test("wake", scan, [idle], before="111")
    test("replaced", scan, [idle], before="111")
    test("race", scan, [idle])
    test("other-adapter", scan, [idle])
    test("stale", scan + " StartDiscovery RemoveDevice Pair Set Connect StopDiscovery",
         [idle, connected], ("auto", "manual"), before="111")
    test("remove-denied", "StartDiscovery RemoveDevice StopDiscovery", [refused], before="111")
    test("temporary", pair, [("011", "SYNC")])
    test("vanish", pair, [("011", "SYNC")])
    test("gone-after-pair", "StartDiscovery Pair Set StopDiscovery " + success,
         [("011", "SYNC"), connected], ("manual", "manual"))
    test("lost-adapter", scan, [("000", "off or missing")])
    test("connected", success, [connected])
    test("busy", success, [connected])
    test("slow", success + " " + scan, [connected, idle], ("manual", "manual"))
    test("cancel", "", [idle], ("cancel",))
    test("cancel-poll", scan, [idle])
    test("cancel-pair", pair + " " + success, [idle, connected], ("manual", "manual"))
    test("cancel-connect", success, [idle])


def main(executable):
    if not shutil.which("dbus-daemon"):
        print("Skipping Linux pairing test (no dbus-daemon)")
        return 77
    DBusGMainLoop(set_as_default=True)
    with tempfile.TemporaryDirectory(prefix="wiicompiled-", dir="/tmp") as directory:
        address = f"unix:path={directory}/bus"
        config = Path(directory) / "bus.conf"
        config.write_text(f"""<busconfig>
            <listen>{address}</listen>
            <policy context="default">
                <allow user="*"/>
                <allow own="*"/>
                <allow send_destination="*"/>
                <allow receive_sender="*"/>
            </policy>
        </busconfig>""")
        with subprocess.Popen(["dbus-daemon", "--nofork", "--print-address=1", f"--config-file={config}"],
                              stdout=subprocess.PIPE, text=True) as daemon:
            try:
                check(daemon.stdout.readline().strip().split(",")[0] == address, "private bus failed")
                cases(address, executable)
            finally:
                daemon.terminate()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
