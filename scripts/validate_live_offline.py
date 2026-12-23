#!/usr/bin/env python3
"""Recompute G6: the CXL memory went away while a program kept using it.

Everything is read again from the raw events, the topology and the kernel log. The numbers
the Guest program prints about itself are not used.
"""
import json
import re
from pathlib import Path

from validate_migration import document, load, require, validate_topology

PAGES = 32768
LATER_PAGES = 256
SETTLE = 20000
WAIT_LIMIT_MS = 10000
EINTR = 4


def events(shared, run_id):
    text = load(shared, "live-offline.jsonl")
    require(text and text.endswith("\n"), "Empty or truncated live-offline evidence")
    result = [json.loads(line) for line in text.splitlines()]
    for event in result:
        require(isinstance(event, dict) and event.get("schema_version") == 1 and event.get("run_id") == run_id
                and event.get("scenario") == "live-offline"
                and event.get("evidence_basis") == "guest_kernel_measured", "Wrong run or scenario evidence")
    times = [event["at_ms"] for event in result]
    require(times == sorted(times), "Events are out of order")
    return result


class Reader:
    """Takes the events in order and follows the working program through all of them."""

    def __init__(self, raw):
        self.raw, self.index, self.operations = raw, 0, 0

    def take(self, kind, **expected):
        require(self.index < len(self.raw), f"Missing event: {kind}")
        event = self.raw[self.index]
        self.index += 1
        require(event.get("kind") == kind, f"Expected {kind}, found {event.get('kind')}")
        for key, value in expected.items():
            require(type(event.get(key)) is type(value) and event[key] == value,
                    f"Unexpected {key} in {kind}: {event.get(key)}")
        return event

    def worker(self, event, more=1):
        worker = event["worker"]
        require(worker["wrong_pages"] == 0, "The working program read wrong data")
        done = worker["operations"] - self.operations
        require(done >= more, "The working program did not keep working")
        self.operations = worker["operations"]
        return done

    def snapshot(self, stage, node, held):
        event = self.take("snapshot", stage=stage, held_node=held)
        require(event["nodes"] == [node] * PAGES, f"Unexpected place of the data: {stage}")
        self.worker(event)

    def write(self, stage, name, request, before, after):
        event = self.take("write", stage=stage, block=name, requested=request, before=before, after=after)
        return event, self.worker(event, 0)


def kernel_moves(event, reason):
    """Pages the kernel says it moved, from its own trace lines."""
    require(event["lost_moves"] == 0, "The kernel's record of the moves is incomplete")
    total = 0
    for line in event["moves"]:
        match = re.search(r"mm_migrate_pages: nr_succeeded=([0-9]+) .* reason=(\w+)$", line)
        require(match is not None, "Unreadable trace line")
        total += int(match[1]) if match[2] == reason else 0
    return total


def held_block(event, blocks):
    address = event["physical_address"]
    owners = [block["name"] for block in blocks if block["start"] <= address < block["start"] + block["size"]]
    require(len(owners) == 1 and event["block"] == owners[0], "The page in the pipe is in another block")
    others = [block["name"] for block in blocks if block["name"] != owners[0]]
    require(event["order"] == others + owners, "Unexpected order of the blocks")
    return owners[0], others


def validate(shared, run_id):
    topology = document(shared, "topology.json", run_id)
    fast, slow = validate_topology(shared, topology, run_id)
    raw = Reader(events(shared, run_id))

    start = raw.take("handed_over", bytes=4096)
    blocked, others = held_block(start, topology["blocks"])
    require(raw.take("later_ready")["answer"] ==
            {"first_page_node": slow, "rule": {"bind": True, "nodes": [slow]}}, "The second program did not start on CXL")
    raw.snapshot("working", slow, slow)

    # First try: every block but one goes, the one with the page in the pipe does not.
    for name in others:
        event, _ = raw.write("first_try", name, "offline", "online", "offline")
        require(event["errno"] == 0 and event["interrupted"] is False, "A free block did not go offline")
    event, during_wait = raw.write("first_try", blocked, "offline", "online", "online")
    require(event["errno"] == EINTR and event["interrupted"] is True and event["waited_ms"] >= WAIT_LIMIT_MS,
            "The kernel gave up without a signal")
    require(during_wait >= SETTLE, "The working program did not keep working during the wait")
    frame = start["physical_address"] // 4096
    require(f"migrating pfn {frame:x} failed" in load(shared, "dmesg.log"),
            "The kernel log does not name the page in the pipe")
    raw.snapshot("stuck", fast, slow)
    first = raw.take("kernel_moves", stage="first_try")
    require(kernel_moves(first, "memory_hotplug") >= PAGES, "The removal did not move the data")
    require(first["refused_times"] > 1 and first["refused_example"].endswith("reason=memory_hotplug"),
            "The kernel did not keep trying")

    # Put back: the blocks return, the data does not move back by itself.
    for name in reversed(others):
        event, _ = raw.write("put_back", name, "online_movable", "offline", "online")
        require(event["errno"] == 0, "A block did not come back")
    raw.snapshot("put_back", fast, slow)

    # Second try, after somebody has read the pipe: all blocks go.
    raw.take("moved_again")
    raw.snapshot("second_start", slow, slow)
    require(kernel_moves(raw.take("kernel_moves", stage="moved_again"), "syscall_or_cpuset") >= PAGES,
            "The data was not moved back by request")
    raw.take("taken_over", wrong_words=0)
    for name in others + [blocked]:
        event, _ = raw.write("second_try", name, "offline", "online", "offline")
        require(event["errno"] == 0 and event["interrupted"] is False, "A block did not go in the second try")
    raw.snapshot("empty", fast, fast)
    second = raw.take("kernel_moves", stage="second_try")
    require(kernel_moves(second, "memory_hotplug") >= PAGES + 1, "The second removal did not move everything")
    dax, region = topology["daxdev"], topology["region"]
    for argv in (["daxctl", "reconfigure-device", "--mode=devdax", dax],
                 ["cxl", "disable-region", region], ["cxl", "destroy-region", region]):
        raw.take("command", argv=argv, status=0)
    raw.take("removed", blocks=[], region_exists=False, dax_exists=False)

    # The second program may use only CXL, and there is none left.
    later = raw.take("later_asked")
    require(later["exit_code"] == 0 and later["signal"] is None
            and later["answer"]["nodes"] == [fast] * LATER_PAGES, "Unexpected end of the second program")
    raw.snapshot("removed", fast, fast)
    end = raw.take("finished", checked_pages=PAGES, wrong_pages=0)
    raw.worker(end, 0)
    require(raw.index == len(raw.raw), "Unexpected events at the end")
    return {"status": "PASS", "gates": {"G6": "PASS"}, "blocks": len(others) + 1, "stuck_block": blocked,
            "waited_ms": event_wait(raw.raw, blocked), "operations": raw.operations,
            "operations_while_stuck": during_wait, "refused_times": first["refused_times"],
            "refused_times_second_try": second["refused_times"], "wrong_pages": 0,
            "rule_after_removal": later["answer"]["rule"], "evidence_basis": "guest_kernel_measured"}


def event_wait(raw, blocked):
    return next(event["waited_ms"] for event in raw
                if event["kind"] == "write" and event["stage"] == "first_try" and event["block"] == blocked)


def validate_live_offline(shared: Path, run_id: str) -> dict:
    """Validate the observations only; the caller proves Guest identity and console health."""
    try:
        return validate(Path(shared), run_id)
    except (KeyError, TypeError, AttributeError, IndexError, OSError, UnicodeError, json.JSONDecodeError) as exc:
        raise ValueError(f"Malformed live-offline evidence: {exc}") from exc
