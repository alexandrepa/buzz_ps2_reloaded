"""Harness regressions without launching the game (uses the neighbouring harness import)."""
import contextlib
import io
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch
from types import SimpleNamespace

spec = importlib.util.spec_from_file_location('native_play', Path(__file__).parents[1] / 'tools/dev/native_play.py')
play = importlib.util.module_from_spec(spec)
spec.loader.exec_module(play)


class FakeRunner:
    instances = []

    def __init__(self, *args):
        self.closed = self.waited = self.terminated = False
        self.pressed = set()
        self.sock_path = '/tmp/fake-buzz.sock'
        self.proc = SimpleNamespace(pid=123, wait=lambda **_: setattr(self, 'waited', True),
                                    terminate=lambda: setattr(self, 'terminated', True))
        self.file = self.sock = SimpleNamespace(close=lambda: None)
        self.instances.append(self)

    def alive(self):
        return True

    @classmethod
    def attach(cls, *args):
        return cls()

    def disconnect(self):
        self.file.close()
        self.sock.close()

    def shot(self, path):
        Path(path).write_bytes(b'P6\n1 1\n255\n\0\0\0')
        return True

    def cmd(self, command):
        return 'pc=100000 ' + ' '.join(['0'] * 32) if command == 'regs' else 'ok'

    def press(self, button, *args):
        self.pressed.add(button)

    def close(self):
        self.closed = True


class HarnessTests(unittest.TestCase):
    def test_gpu_abort_requires_timeout_and_exact_runner_pid(self):
        message = 'amdgpu: ring gfx_0.0.0 timeout\namdgpu: Process ps2EntryRunner pid 1234 thread ps2EntryRu:cs0 pid 1235'
        self.assertTrue(play.runner_gpu_fault(message, 1234))
        self.assertFalse(play.runner_gpu_fault(message, 123))
        self.assertFalse(play.runner_gpu_fault(message, 9999))
        self.assertFalse(play.runner_gpu_fault(message.replace('timeout', 'completed'), 1234))

    def test_gpu_fault_saves_diagnostics_and_bypasses_hold(self):
        message = 'amdgpu: ring gfx_0.0.0 timeout\namdgpu: Process ps2EntryRunner pid 123 thread cs0 pid 124'
        with patch.object(play.subprocess, 'run', return_value=SimpleNamespace(stdout=message)):
            events, held, runner = self.run_fake(
                ['--minutes', '0.1', '--abort-gpu-hang', '--hold'], [])
        self.assertIn('gpu_fault_abort', [e['event'] for e in events])
        self.assertFalse(held)
        self.assertTrue(runner.closed)
        self.assertFalse(runner.waited)

    def test_kernel_reader_failure_does_not_abort_game(self):
        with patch.object(play.subprocess, 'run', side_effect=OSError('journal unavailable')):
            events, _, _ = self.run_fake(
                ['--minutes', '0.1', '--abort-gpu-hang', '--visual-freeze-seconds', '0'], [])
        self.assertIn('gpu_watch_error', [e['event'] for e in events])
        self.assertIn('question', [e['event'] for e in events])
        self.assertNotIn('gpu_fault_abort', [e['event'] for e in events])

    def run_fake(self, args, steps, wait_error=None, target_choice=False, category_after=None,
                 round_pack='test_pointbuilder'):
        clock = [0.0]
        question = [0]

        def sleep(seconds):
            clock[0] += seconds

        def next_question(_):
            question[0] += 1
            if category_after is not None:
                chosen = clock[0] >= category_after and {'p1.blue', 'p2.blue'} <= FakeRunner.instances[-1].pressed
                return dict(db_id=2 if chosen else 1, speech_id=1, pack='test_pointstealer')
            if target_choice:
                confirmed = {'p1.red', 'p2.red'} <= FakeRunner.instances[-1].pressed
                return dict(db_id=2 if confirmed else 1, speech_id=1, pack='test_piefight')
            return dict(db_id=question[0], speech_id=question[0], pack=round_pack)

        with tempfile.TemporaryDirectory() as work:
            Path(work, 'screen.png').touch()
            from PIL import Image
            Image.new('RGB',(1,1)).save(Path(work, '04_main_menu.png'))
            with patch.object(play, 'Runner', FakeRunner), patch.object(play, 'STEPS', steps), \
                 patch.object(play, 'SOLO_STEPS', steps), \
                 patch.object(play.time, 'time', lambda: clock[0]), patch.object(play.time, 'sleep', sleep), \
                 patch.object(play.ctl, 'current_question', next_question), \
                 patch.object(play, 'wait_for_screen', side_effect=wait_error), \
                 patch.dict(play.os.environ, {'BUZZ_WORK': work}), \
                 patch.object(play.sys, 'argv', ['native_play', '--refs', work] + args):
                with contextlib.redirect_stdout(io.StringIO()):
                    play.main()
            root = next(Path(work).glob('play_*'))
            events = [json.loads(line) for line in (root / 'events.jsonl').read_text().splitlines()]
            return events, (root / 'hold.txt').exists(), FakeRunner.instances[-1]

    def test_frozen_picture_detected_despite_changing_questions(self):
        events, _, runner = self.run_fake(
            ['--minutes', '1', '--shot-every', '1', '--visual-freeze-seconds', '5'], [])
        freeze = next(event for event in events if event['event'] == 'freeze')
        self.assertEqual(freeze['reason'], 'unchanged_frame')
        self.assertGreater(freeze['questions'], 1)
        self.assertTrue(runner.closed)

    def test_return_to_menu_after_final_round_preserves_runner(self):
        events, held, runner = self.run_fake(
            ['--minutes', '1', '--hold-after-game', '--shot-every', '1'], [],
            round_pack='test_finalcountdown')
        self.assertIn('game_completed', [e['event'] for e in events])
        self.assertTrue(held)
        self.assertTrue(runner.waited)
        self.assertFalse(runner.pressed)

    def test_menu_resemblance_before_final_round_does_not_end_game(self):
        events, held, _ = self.run_fake(
            ['--minutes', '0.1', '--hold-after-game', '--shot-every', '1'], [])
        self.assertNotIn('game_completed', [e['event'] for e in events])
        self.assertFalse(held)

    def test_solo_menu_after_stop_the_clock_preserves_runner(self):
        events, held, runner = self.run_fake(
            ['--solo', '--minutes', '1', '--hold-after-game', '--shot-every', '1'], [],
            round_pack='test_stoptheclock')
        self.assertIn('game_completed', [e['event'] for e in events])
        self.assertTrue(held)
        self.assertTrue(runner.waited)

    def test_solo_answers_use_only_the_active_player(self):
        events, _, runner = self.run_fake(
            ['--solo', '--minutes', '0.1', '--visual-freeze-seconds', '0'], [])
        self.assertIn('p1.red', runner.pressed)
        self.assertFalse(any(button.startswith('p2.') for button in runner.pressed))
        self.assertTrue(all(e['players']==['p1'] for e in events if e['event']=='confirm'))

    def test_partial_menu_stops_inputs_before_buttons_finish_arriving(self):
        # Reproduces the solo return: the full central layout differs by 30,
        # while the upper front panel already identifies the menu.
        def sig(path, mode):
            return mode

        def distance(actual, reference):
            return 0 if actual == 'menu_top' else 30

        with patch.object(play, 'signature', side_effect=sig), \
             patch.object(play.ctl, 'image_diff', side_effect=distance):
            events, held, runner = self.run_fake(
                ['--solo', '--minutes', '1', '--hold-after-game', '--shot-every', '1'], [],
                round_pack='test_stoptheclock')
        self.assertIn('menu_candidate', [e['event'] for e in events])
        self.assertIn('game_completed', [e['event'] for e in events])
        self.assertFalse(runner.pressed)
        self.assertTrue(held)

    def test_gpu_watch_remains_active_after_completed_game_is_held(self):
        fault='ring gfx_0.0.0 timeout\nProcess ps2EntryRunner pid 123 thread cs0 pid 124'
        with patch.object(play.subprocess, 'run', side_effect=[SimpleNamespace(stdout=''),SimpleNamespace(stdout=fault)]):
            events, held, runner = self.run_fake(
                ['--minutes', '1', '--hold-after-game', '--abort-gpu-hang', '--shot-every', '1'], [],
                round_pack='test_finalcountdown')
        self.assertTrue(held)
        self.assertTrue(runner.terminated)
        self.assertIn('game_completed', [e['event'] for e in events])
        self.assertIn('gpu_fault_abort', [e['event'] for e in events])

    def test_target_choice_advances_for_either_winner(self):
        events, _, runner = self.run_fake(
            ['--minutes', '0.2', '--visual-freeze-seconds', '0'], [], target_choice=True)
        self.assertEqual([e['db_id'] for e in events if e['event'] == 'question'], [1, 2])
        self.assertTrue({'p1.red', 'p2.red'} <= runner.pressed)
        self.assertGreaterEqual(sum(e['event'] == 'confirm' for e in events), 2)
        self.assertNotIn('freeze', [e['event'] for e in events])

    def test_hold_preserves_runner_on_boot_timeout(self):
        events, held, runner = self.run_fake(['--hold'], [('screen', ['p1.red'])], TimeoutError('boot stuck'))
        self.assertTrue(held)
        self.assertTrue(runner.waited)
        self.assertIn('stuck', [event['event'] for event in events])
        self.assertIn('hold', [event['event'] for event in events])

    def test_late_category_prompt_recovers_before_holding(self):
        events, _, _ = self.run_fake(
            ['--minutes', '0.25', '--freeze-seconds', '5', '--freeze-grace-seconds', '10',
             '--visual-freeze-seconds', '0'], [], category_after=10)
        self.assertIn('input_retry', [e['event'] for e in events])
        self.assertEqual([e['db_id'] for e in events if e['event'] == 'question'], [1, 2])
        self.assertNotIn('freeze', [e['event'] for e in events])

    def test_no_progress_still_holds_after_bounded_retries(self):
        events, _, _ = self.run_fake(
            ['--minutes', '1', '--freeze-seconds', '5', '--freeze-grace-seconds', '5',
             '--visual-freeze-seconds', '0'], [], category_after=999)
        freeze = next(e for e in events if e['event'] == 'freeze')
        self.assertGreaterEqual(freeze['since'], 10)
        self.assertEqual(freeze['reason'], 'no_question')

    def test_attach_skips_boot(self):
        events, _, _ = self.run_fake(
            ['--attach', '/tmp/fake.sock', '123', '--minutes', '0.1'],
            [('screen', ['p1.red'])], AssertionError('must not reboot an attached runner'))
        self.assertTrue(events[0]['attached'])
        self.assertNotIn('step', [e['event'] for e in events])

    def test_detaching_leaves_existing_game_running(self):
        runner = play.Runner.__new__(play.Runner)
        runner.owns_process = False
        runner.file, runner.sock, runner.proc = Mock(), Mock(), Mock()
        runner.close()
        runner.file.close.assert_called_once()
        runner.sock.close.assert_called_once()
        runner.proc.terminate.assert_not_called()
        runner.proc.kill.assert_not_called()


if __name__ == '__main__':
    unittest.main()
