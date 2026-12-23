"""Synthetic evidence shows what the G6 check refuses; it is never Guest evidence."""
import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import validate_live_offline as validator
import test_migration_evidence as topology_fixtures

FAST, SLOW = 0, 1


class LiveOfflineEvidenceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        topology_fixtures.MigrationEvidenceTests.setUpClass()
        fixtures = topology_fixtures.MigrationEvidenceTests
        cls.topology, cls.topology_raw = copy.deepcopy(fixtures.topology), copy.deepcopy(fixtures.raw)
        cls.run_id = fixtures.header["run_id"]
        cls.iomem = "200000000-23fffffff : dax0.0\n  200000000-23fffffff : System RAM (kmem)\n"
        blocks = cls.topology["blocks"]
        cls.blocked = blocks[1]["name"]
        others = [block["name"] for block in blocks if block["name"] != cls.blocked]
        address = blocks[1]["start"] + 5 * 4096
        cls.dmesg = f"[    6.4] migrating pfn {address // 4096:x} failed ret:1\n"
        cls.events, cls.clock, cls.steps = [], 0, 0

        def add(kind, more=None, **values):
            cls.clock += 1
            event = {"schema_version": 1, "run_id": cls.run_id, "scenario": "live-offline",
                     "evidence_basis": "guest_kernel_measured", "at_ms": cls.clock, "kind": kind, **values}
            if more is not None:
                cls.steps += more
                event["worker"] = {"operations": cls.steps, "wrong_pages": 0, "longest_step_us": 9}
            cls.events.append(event)

        def place(stage, node, held):
            add("snapshot", 30000, stage=stage, nodes=[node] * validator.PAGES, held_node=held)

        def write(stage, name, requested, before, after, **values):
            add("write", values.pop("more", 0), stage=stage, block=name, requested=requested, before=before, after=after,
                **{"errno": 0, "interrupted": False, "waited_ms": 1, **values})

        def moves(stage, pages, reason, refused=0):
            line = ("tierlab-1 [000] ..... 9.0: mm_migrate_pages: nr_succeeded={} nr_failed={} nr_thp_succeeded=0 "
                    "nr_thp_failed=0 nr_thp_split=0 nr_split=0 mode=MIGRATE_SYNC reason={}")
            add("kernel_moves", stage=stage, moves=[line.format(pages - 100, 0, reason), line.format(100, 1, reason)],
                lost_moves=0, refused_times=refused, refused_example=line.format(0, 1, reason) if refused else "")

        add("handed_over", bytes=4096, physical_address=address, block=cls.blocked, order=others + [cls.blocked])
        add("later_ready", answer={"first_page_node": SLOW, "rule": {"bind": True, "nodes": [SLOW]}})
        place("working", SLOW, SLOW)
        for name in others:
            write("first_try", name, "offline", "online", "offline")
        write("first_try", cls.blocked, "offline", "online", "online", errno=4, interrupted=True, waited_ms=10000, more=900000)
        place("stuck", FAST, SLOW)
        moves("first_try", validator.PAGES, "memory_hotplug", refused=25000)
        for name in reversed(others):
            write("put_back", name, "online_movable", "offline", "online")
        place("put_back", FAST, SLOW)
        add("moved_again", asked_pages=validator.PAGES)
        place("second_start", SLOW, SLOW)
        moves("moved_again", validator.PAGES, "syscall_or_cpuset")
        add("taken_over", wrong_words=0)
        for name in others + [cls.blocked]:
            write("second_try", name, "offline", "online", "offline")
        place("empty", FAST, FAST)
        moves("second_try", validator.PAGES + 1, "memory_hotplug")
        for argv in (["daxctl", "reconfigure-device", "--mode=devdax", "dax0.0"],
                     ["cxl", "disable-region", "region0"], ["cxl", "destroy-region", "region0"]):
            add("command", argv=argv, status=0, output="")
        add("removed", blocks=[], region_exists=False, dax_exists=False)
        add("later_asked", exit_code=0, signal=None,
            answer={"nodes": [FAST] * validator.LATER_PAGES, "rule": {"bind": True, "nodes": [FAST]}})
        place("removed", FAST, FAST)
        add("finished", 5, checked_pages=validator.PAGES, wrong_pages=0)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="synthetic-live-offline-")
        self.addCleanup(self.temp.cleanup)
        self.shared = Path(self.temp.name)
        self.raw = copy.deepcopy(self.events)
        self.log = self.dmesg

    def validate(self):
        (self.shared / "topology.json").write_text(json.dumps(self.topology))
        for key, value in self.topology_raw.items():
            (self.shared / (key + ".json")).write_text(json.dumps({**self.topology, "data": value}))
        (self.shared / "iomem.txt").write_text(self.iomem)
        (self.shared / "dmesg.log").write_text(self.log)
        (self.shared / "live-offline.jsonl").write_text("".join(json.dumps(event) + "\n" for event in self.raw))
        return validator.validate_live_offline(self.shared, self.run_id)

    def find(self, kind, **values):
        return next(event for event in self.raw if event["kind"] == kind
                    and all(event.get(key) == value for key, value in values.items()))

    def refused(self, reason):
        with self.assertRaisesRegex(ValueError, reason):
            self.validate()

    def test_the_whole_story_passes(self):
        result = self.validate()
        self.assertEqual(result["gates"], {"G6": "PASS"})
        self.assertEqual(result["stuck_block"], self.blocked)
        self.assertEqual(result["waited_ms"], 10000)
        self.assertEqual(result["operations_while_stuck"], 900000)

    def test_one_wrong_page_is_enough_to_fail(self):
        self.find("snapshot", stage="stuck")["worker"]["wrong_pages"] = 1
        self.refused("wrong data")

    def test_wrong_data_in_the_last_check(self):
        self.find("finished")["wrong_pages"] = 1
        self.refused("wrong_pages")

    def test_a_program_that_stood_still_did_not_work_through_the_removal(self):
        stuck = self.find("write", block=self.blocked, stage="first_try")
        stuck["worker"]["operations"] -= 900000
        self.refused("during the wait")

    def test_one_page_left_on_the_removed_memory(self):
        self.find("snapshot", stage="empty")["nodes"][77] = SLOW
        self.refused("place of the data: empty")

    def test_the_page_in_the_pipe_must_stay_until_somebody_reads_it(self):
        self.find("snapshot", stage="stuck")["held_node"] = FAST
        self.refused("held_node")

    def test_the_block_must_get_stuck_and_need_a_signal(self):
        stuck = self.find("write", block=self.blocked, stage="first_try")
        stuck["interrupted"] = False
        self.refused("without a signal")

    def test_another_error_is_not_the_interrupted_wait(self):
        self.find("write", block=self.blocked, stage="first_try")["errno"] = 16
        self.refused("without a signal")

    def test_the_kernel_log_must_name_the_same_page(self):
        self.log = "[    6.4] migrating pfn 1234 failed ret:1\n"
        self.refused("kernel log")

    def test_pages_moved_for_another_reason_do_not_count(self):
        event = self.find("kernel_moves", stage="first_try")
        event["moves"] = [line.replace("memory_hotplug", "compaction") for line in event["moves"]]
        self.refused("did not move the data")

    def test_a_lost_part_of_the_kernel_record(self):
        self.find("kernel_moves", stage="second_try")["lost_moves"] = 3
        self.refused("incomplete")

    def test_the_kernel_must_have_kept_trying(self):
        self.find("kernel_moves", stage="first_try")["refused_times"] = 0
        self.refused("keep trying")

    def test_the_stuck_block_is_found_from_the_address(self):
        self.find("handed_over")["physical_address"] = self.topology["blocks"][3]["start"]
        self.refused("another block")

    def test_a_block_that_was_not_put_back(self):
        self.raw.remove(self.find("write", stage="put_back"))
        self.refused("Unexpected block")

    def test_memory_that_is_still_there(self):
        self.find("removed")["blocks"] = [{"block": self.blocked, "state": "offline"}]
        self.refused("blocks in removed")

    def test_a_killed_second_program_is_not_a_quiet_success(self):
        self.find("later_asked").update(exit_code=None, signal=9, answer=None)
        self.refused("second program")

    def test_missing_end_and_extra_events(self):
        last = self.raw.pop()
        self.refused("Missing event")
        self.raw += [last, copy.deepcopy(last)]
        self.refused("at the end")

    def test_events_of_another_run_are_refused(self):
        self.raw[4]["run_id"] = "another"
        self.refused("Wrong run")

    def test_times_must_go_forward(self):
        self.raw[5]["at_ms"] = 0
        self.refused("out of order")


if __name__ == "__main__":
    unittest.main()
