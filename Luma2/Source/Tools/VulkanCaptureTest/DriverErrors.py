"""The errors the display drivers logged since a time (UTC, ISO 8601): the driver can recover from one without the app or the validation layer noticing.
Without arguments: prints the time now, for a later call. Exit code: 1 with errors, or when the log can't be read."""
import datetime
import subprocess
import sys
import time as clock
import xml.etree.ElementTree as ElementTree

# 13 and 153: NVIDIA's gpu exceptions, 14: its other errors, 4101: Windows restarted a display driver. And whatever else they, or the hardware, log as a warning or worse.
QUERY = ("*[System[Provider[@Name='nvlddmkm' or @Name='Display' or @Name='amdkmdag' or @Name='amdwddmg' or @Name='Microsoft-Windows-WHEA-Logger'] and "
         "(EventID=13 or EventID=14 or EventID=153 or EventID=4101 or Level=1 or Level=2 or Level=3) and TimeCreated[@SystemTime>='{}']]]")
SPACE = "{http://schemas.microsoft.com/win/2004/08/events/event}"


def get_time():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%fZ")


def read(since):
    """Whether there are any, and the lines about them"""
    datetime.datetime.fromisoformat(since)  # The query takes anything, and finds nothing
    result = subprocess.run(["wevtutil", "qe", "System", "/q:" + QUERY.format(since), "/f:xml", "/e:Events"], stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace")
    if result.returncode:
        return True, f"  FAIL the System log can't be read: {result.stderr.strip()}"
    lines = []
    for event in ElementTree.fromstring(result.stdout):
        system = event.find(SPACE + "System")
        time = datetime.datetime.fromisoformat(system.find(SPACE + "TimeCreated").get("SystemTime")).astimezone()
        details = " | ".join(data.text for data in event.iter(SPACE + "Data") if data.text and " " in data.text)
        lines.append(f"  FAIL {time:%H:%M:%S.%f} {system.find(SPACE + 'Provider').get('Name')} {system.find(SPACE + 'EventID').text}: {details}")
    # The log is the whole system's: the times tell which app it was
    return bool(lines), "\n".join([*lines, f"  {len(lines)} driver errors"])


def read_last(since):
    """After the last app: Windows writes an error of its end a moment later"""
    clock.sleep(1.5)
    return read(since)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(get_time())
        sys.exit(0)
    found, text = read(sys.argv[1])
    print(text)
    sys.exit(int(found))
