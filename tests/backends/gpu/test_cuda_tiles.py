"""Compile offline everywhere, then exercise the available CUDA device via dlopen."""
import csv
import ctypes as C
from dataclasses import replace
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from unittest import TestCase
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / 'cfabric'
sys.path[:0] = [str(ROOT/'runtime/python'), str(ROOT/'examples/chapel')]
from cfabric_cuda import Device, GraphCaptureError, check
import project_cuda
from project_cuda import (AutoGraph, Layer, Projection, ResidualProjection, compile_projection,
                          compile_residual, resident_chain, save_package)


def compile_ptx(path, source, *flags):
    inputs = [source] if isinstance(source, Path) else ['-e', source]
    subprocess.run([CF, '--gpu=cuda', '-I'+str(ROOT/'include'), *flags, *inputs, '-o', path],
                   check=True)
    ptx = path.read_text()
    if shutil.which('ptxas'):
        arch = ptx.split('.target ')[1].split()[0]
        if arch == "sm_70":
            arch = "sm_80"  # CUDA 13 retired offline Volta assembly.
        if arch in subprocess.check_output(['ptxas', '--help'], text=True):
            subprocess.run(['ptxas', '-arch='+arch, path, '-o', path.with_suffix('.cubin')],
                           check=True)
    return ptx


def mock_device():
    cu = Mock()
    for fn in ('cuInit cuDeviceGet cuDeviceComputeCapability cuDriverGetVersion '
               'cuDevicePrimaryCtxRetain cuCtxPushCurrent_v2 cuCtxPopCurrent_v2 '
               'cuMemAlloc_v2 cuMemFree_v2 cuMemcpyHtoD_v2 cuMemcpyDtoH_v2 cuModuleLoadData '
               'cuModuleUnload cuModuleGetFunction cuLaunchKernel cuCtxSynchronize '
               'cuStreamDestroy_v2 cuStreamBeginCapture_v2 cuGraphDestroy cuGraphLaunch '
               'cuGraphExecDestroy').split():
        getattr(cu, fn).return_value = 0

    def handle(out, value):
        C.cast(out, C.POINTER(C.c_void_p))[0] = value
        return 0

    cu.cuStreamCreate.side_effect = lambda out, flags: handle(out, 1)
    cu.cuStreamEndCapture.side_effect = lambda stream, out: handle(out, 2)
    cu.cuGraphInstantiateWithFlags.side_effect = lambda out, graph, flags: handle(out, 3)
    return Device(cu)


def session_lifetime():
    # Check allocation and cleanup even on hosts without a CUDA driver.
    gpu = mock_device()
    cu = gpu.cu
    test = TestCase()
    data = (C.c_int*4)()
    steps = [('kernel', [(0, 0), (1, 0)], 1, 32)]
    with gpu.session() as session:
        with test.assertRaises(ValueError):
            session.prepare_chain([])
        x, y = session.upload(data), session.empty(type(data))
        launch = session.prepare(steps, [x, y])
        launch(3)
        x.write(data)
        launch()
        y.read(data)
        assert cu.cuMemAlloc_v2.call_count == 3  # x, y and argument slots
        assert cu.cuModuleLoadData.call_count == 1
        assert cu.cuMemcpyHtoD_v2.call_count == 3
        assert cu.cuMemcpyDtoH_v2.call_count == 1
        assert cu.cuLaunchKernel.call_count == 4 and cu.cuCtxSynchronize.call_count == 2
        with test.assertRaises(TypeError):
            x.write((C.c_int*3)())
        with test.assertRaises(ValueError):
            launch(0)
    for op in (launch, lambda: x.write(data), lambda: y.read(data), lambda: session.upload(data)):
        with test.assertRaisesRegex(RuntimeError, 'closed'):
            op()
    # Failure binding the second stage must release the first and its arguments.
    cu.cuModuleGetFunction.side_effect = [0, 42]
    with test.assertRaisesRegex(RuntimeError, 'driver error 42'):
        with gpu.session() as session:
            x, y = session.upload(data), session.empty(type(data))
            session.prepare_chain([(steps, [x, y]), (steps, [y, x])])
    assert cu.cuMemFree_v2.call_count == cu.cuMemAlloc_v2.call_count == 6
    assert cu.cuModuleUnload.call_count == cu.cuModuleLoadData.call_count == 3
    assert cu.cuCtxPopCurrent_v2.call_count == cu.cuCtxPushCurrent_v2.call_count == 2


def graph_lifetime():
    test = TestCase()
    steps = [('first', [(0, 0)], 1, 32), ('second', [(0, 0)], 2, 64)]
    gpu = mock_device()
    cu = gpu.cu
    with gpu.session() as session:
        x = session.empty(C.c_int*64)
        launch = session.prepare(steps, [x], graph=True)
        assert cu.cuLaunchKernel.call_count == 2
        assert all(call.args[8].value == 1 for call in cu.cuLaunchKernel.call_args_list)
        assert cu.cuGraphDestroy.call_args.args[0].value == 2
        assert cu.cuStreamDestroy_v2.call_count == 1
        cu.cuGraphLaunch.assert_not_called()
        cu.cuGraphExecDestroy.assert_not_called()
        with test.assertRaises(ValueError):
            launch(0)
        launch(3)
        launch()
        assert cu.cuLaunchKernel.call_count == 2
        assert cu.cuGraphLaunch.call_count == 4 and cu.cuCtxSynchronize.call_count == 2
        assert all(call.args[0].value == 3 and call.args[1] is None
                   for call in cu.cuGraphLaunch.call_args_list)
    calls = [call[0] for call in cu.mock_calls]
    assert calls.index('cuGraphExecDestroy') < calls.index('cuModuleUnload')
    with test.assertRaisesRegex(RuntimeError, 'closed'):
        launch()
    with test.assertRaisesRegex(RuntimeError, 'closed'):
        launch.set_graph(True)

    # Tuning can alternate launch modes without rebinding the modules or arguments.
    cu.reset_mock()
    with gpu.session() as session:
        launch = session.prepare(steps, [session.empty(C.c_int*64)])
        assert not launch.graph
        for enabled in (True, True, False, False, True):
            launch.set_graph(enabled)
            assert launch.graph == enabled
            launch()
        assert cu.cuStreamBeginCapture_v2.call_count == 2
        assert cu.cuGraphExecDestroy.call_count == 1
        assert cu.cuGraphLaunch.call_count == 3
        assert cu.cuModuleLoadData.call_count == 2 and cu.cuMemAlloc_v2.call_count == 3
        launch.set_graph(False)
        cu.cuGraphInstantiateWithFlags.side_effect = [42]
        with test.assertRaisesRegex(GraphCaptureError, 'driver error 42'):
            launch.set_graph(True)
        assert not launch.graph
        launch()
    assert cu.cuGraphExecDestroy.call_count == 2

    # End invalidated captures, preserving the original launch failure.
    for failure in ('cuLaunchKernel', 'cuStreamEndCapture', 'cuGraphInstantiateWithFlags'):
        gpu = mock_device()
        cu = gpu.cu
        if failure != 'cuGraphInstantiateWithFlags':
            cu.cuStreamEndCapture.side_effect = None
            cu.cuStreamEndCapture.return_value = 901
        getattr(cu, failure).side_effect = [0, 42] if failure == 'cuLaunchKernel' else [42]
        with test.assertRaisesRegex(RuntimeError, 'driver error 42'):
            with gpu.session() as session:
                session.prepare(steps, [session.empty(C.c_int*64)], graph=True)
        assert cu.cuStreamEndCapture.call_count == cu.cuStreamDestroy_v2.call_count == 1
        assert cu.cuGraphDestroy.call_count == int(failure == 'cuGraphInstantiateWithFlags')
        assert cu.cuModuleUnload.call_count == 2 and cu.cuMemFree_v2.call_count == 3
        cu.cuGraphExecDestroy.assert_not_called()
        cu.cuGraphLaunch.assert_not_called()

    gpu = mock_device()
    del gpu.cu.cuGraphLaunch
    assert not gpu.supports_graphs
    with gpu.session() as session:
        with test.assertRaisesRegex(RuntimeError, 'lacks graph'):
            session.prepare(steps, [], graph=True)
        with test.assertRaisesRegex(TypeError, 'boolean'):
            session.prepare(steps, [], graph='yes')
        gpu.cu.cuModuleLoadData.assert_not_called()
        session.prepare(steps, [session.empty(C.c_int*64)])()


def resident_transfers():
    gpu = mock_device()
    cu = gpu.cu
    test = TestCase()
    plan = ResidualProjection(gpu, 2, 16, 1, 'BF16', 'SILU', True, True,
                              'projection', 'apply', 'pack', {}, False, Path('unused'))
    w, bias = (C.c_uint16*32)(), (C.c_float*2)()
    x, skip = (C.c_float*16)(), (C.c_float*2)()
    with plan.resident(w, bias) as run:
        # Only the packer ran. Its module, input and argument slots are gone.
        assert cu.cuLaunchKernel.call_count == cu.cuModuleUnload.call_count == 1
        assert cu.cuMemFree_v2.call_count == 2
        assert cu.cuMemcpyDtoH_v2.call_count == 0
        assert cu.cuMemcpyHtoD_v2.call_count == 5  # weights, bias and three argument buffers
        cu.reset_mock()
        with test.assertRaisesRegex(RuntimeError, 'upload'):
            run.launch()
        run.upload(x, skip)
        with test.assertRaisesRegex(RuntimeError, 'launch'):
            run.read()
        run.launch(3)
        assert cu.cuLaunchKernel.call_count == 6 and cu.cuCtxSynchronize.call_count == 1
        assert cu.cuMemcpyDtoH_v2.call_count == 0 and cu.cuMemcpyHtoD_v2.call_count == 2
        out = run.read()
        assert run(x, skip, out=out) is out
        assert cu.cuMemAlloc_v2.call_count == cu.cuModuleLoadData.call_count == 0
        assert cu.cuMemcpyHtoD_v2.call_count == 4 and cu.cuMemcpyDtoH_v2.call_count == 2
        with test.assertRaises(TypeError):
            run.upload(x, (C.c_float*1)())
        with test.assertRaisesRegex(RuntimeError, 'upload'):
            run.launch()
    assert cu.cuMemFree_v2.call_count == 7 and cu.cuModuleUnload.call_count == 2
    with test.assertRaisesRegex(RuntimeError, 'closed'):
        run(x, skip)
    cu.reset_mock()
    with plan.resident(w, bias, graph=True) as run:
        # Packing runs once before capture. Only the projection and activation replay.
        streams = [call.args[8] for call in cu.cuLaunchKernel.call_args_list]
        assert streams[0] is None and [s.value for s in streams[1:]] == [1, 1]
        run(x, skip)
        cu.cuGraphLaunch.assert_called_once()
        cu.cuGraphLaunch.return_value = 42
        with test.assertRaisesRegex(RuntimeError, 'driver error 42'):
            run.launch()
        with test.assertRaisesRegex(RuntimeError, 'launch'):
            run.read()


def chain_transfers():
    test = TestCase()
    gpu = mock_device()
    cu = gpu.cu
    up = Projection(gpu, 3, 2, 'FP32', 'FP32', 'thread', 128, 'up', {}, False, Path('unused'))
    down = ResidualProjection(mock_device(), 2, 3, 1, 'BF16', 'SILU', False, True,
                              'down', 'apply', None, {}, False, Path('unused'))
    a = Layer(up, (C.c_float*6)())
    b = Layer(down, (C.c_uint16*6)(), skip_from='input')
    other_gpu = mock_device()
    other_gpu.device.value = 1
    for layers, reason in [
            ((), 'at least one'),
            ((a, a), 'shape'),
            ((a, replace(b, plan=replace(down, batch=2))), 'shape'),
            ((a, replace(b, plan=replace(down, gpu=other_gpu))), 'device'),
            ((a, replace(b, skip_from=0)), 'residual shape'),
            ((a, replace(b, skip_from=1)), 'earlier'),
            ((a, replace(b, skip_from=-1)), 'earlier'),
            ((replace(a, skip_from='input'),), 'does not use a residual'),
            ((a, b, replace(a, plan=replace(up, features='FP16'))), 'FP32'),
            ((replace(a, plan=replace(up, features='BF16')), b), 'FP32')]:
        with test.assertRaisesRegex(ValueError, reason):
            with resident_chain(*layers):
                raise AssertionError('invalid chain accepted')
    cu.cuMemAlloc_v2.assert_not_called()
    x = (C.c_float*2)(1, 2)
    for graph in (False, True):
        with resident_chain(a, b, graph=graph) as run:
            cu.reset_mock()
            run.upload(x)
            run.launch(4)
            assert cu.cuLaunchKernel.call_count == (0 if graph else 12)
            assert cu.cuGraphLaunch.call_count == (4 if graph else 0)
            assert cu.cuCtxSynchronize.call_count == 1
            cu.cuMemcpyDtoH_v2.assert_not_called()
            run.read()
            assert cu.cuMemcpyHtoD_v2.call_count == cu.cuMemcpyDtoH_v2.call_count == 1
            cu.cuMemAlloc_v2.assert_not_called()
            cu.cuModuleLoadData.assert_not_called()
            cu.cuStreamBeginCapture_v2.assert_not_called()
    with up.resident(a.weights, graph=True) as run:
        cu.reset_mock()
        run(x)
        cu.cuGraphLaunch.assert_called_once()
    with resident_chain(a, replace(b, skip_from=None), a, replace(b, skip_from=None)) as run:
        cu.reset_mock()
        run(x, x, x)
        assert cu.cuMemcpyHtoD_v2.call_count == 3 and cu.cuMemcpyDtoH_v2.call_count == 1
        with test.assertRaises(TypeError):
            run.upload(x, x)
        with test.assertRaisesRegex(RuntimeError, 'upload'):
            run.launch()

    # Count 4-float activations independently of weights and argument slots.
    square = Layer(replace(up, rows=4, cols=4), (C.c_float*16)())
    residual = Layer(replace(down, rows=4, cols=4), (C.c_uint16*16)(), skip_from=0)
    for layers, outputs in [([square]*6, 2), ([square]*3 + [residual]*3, 3)]:
        cu.reset_mock()
        with resident_chain(*layers):
            sizes = [call.args[1].value for call in cu.cuMemAlloc_v2.call_args_list]
            assert sizes.count(C.sizeof(C.c_float*4)) == 1 + outputs  # Keep x for replays.
        assert cu.cuMemFree_v2.call_count == len(sizes)


def graph_selection(tmp):
    test = TestCase()
    gpu = mock_device()
    gpu.identity = lambda: dict(uuid='test', driver=gpu.version)
    cu = gpu.cu
    up = Projection(gpu, 2, 2, 'FP32', 'FP32', 'thread', 128, 'up', {}, False, tmp/'up', tmp)
    down = ResidualProjection(gpu, 2, 2, 1, 'BF16', 'SILU', False, True,
                              'down', 'apply', None, {}, False, tmp/'down')
    a = Layer(up, (C.c_float*4)())
    b = Layer(down, (C.c_uint16*4)(), skip_from='input')
    x = (C.c_float*2)(1, 2)
    for bad in (True, 0, -1, 1.5):
        with test.assertRaises(ValueError):
            AutoGraph(bad)
    with test.assertRaises(TypeError):
        AutoGraph(2, retune=1)

    def select(uses, count=3, *, first=a, second=b, retune=False):
        with resident_chain(first, second, graph=AutoGraph(uses, retune)) as run:
            assert run.comparison is None
            run.upload(x)
            run.launch(count)
            return run.graph, run.comparison

    # Each launch saves 3 us. Setup costs 9 us including 2 us of first-launch overhead.
    times = dict(direct=[10000]*7, graph=[7000]*7, first=[9000]*7, capture=[7000]*6+[1000000])
    with patch('project_cuda._measure_graph', return_value=times) as probe:
        with test.assertRaisesRegex(ValueError, 'positive'):
            select(1, count=0)
        probe.assert_not_called()
        graph, cost = select(3)
        assert not graph and not cost.cached and cost.min_graph_uses == 4
        assert cost.graph_wins == 0 and cost.median_min_graph_uses == 4
        assert cost.capture_us == 7 and cost.first_launch_extra_us == 2
        assert cost.estimated_us == {'direct': 10, 'graph': 10}
        cu.cuStreamBeginCapture_v2.assert_not_called()
        graph, reused = select(4, first=replace(a, weights=(C.c_float*4)(1, 2, 3, 4)))
        assert graph and reused.cached and reused.profile_path == cost.profile_path
        assert reused.graph_wins == 6  # One expensive capture is tolerated.
        assert reused.estimated_us['graph'] == 9.25
        probe.assert_called_once()
        assert cu.cuGraphLaunch.call_count == 3
        assert not select(4, count=1)[1].cached
        assert not select(4, second=replace(b, skip_from=0))[1].cached
        assert not select(4, first=replace(a, plan=replace(up, ptx='changed')))[1].cached
        assert not select(4, first=replace(a, plan=replace(up, threads=64)))[1].cached
        gpu.version += 1
        assert not select(4)[1].cached
        gpu.version -= 1
        before = cost.profile_path.read_bytes()
        probe.return_value = dict(times, first=[])
        with test.assertRaisesRegex(RuntimeError, 'incomplete'):
            select(4, retune=True)
        assert cost.profile_path.read_bytes() == before
        probe.return_value = dict(times, first=[8000]*7, graph=[10000]*7)
        graph, cost = select(10000, retune=True)
        assert not graph and cost.min_graph_uses is None and cost.first_launch_extra_us == 0
        assert select(10000)[1].cached
        cost.profile_path.write_text('broken')
        assert not select(10000)[1].cached

    # A second slow capture ties at four calls. Re-evaluate the same samples
    # at five calls without another probe. Ties never count as wins.
    slow = dict(times, capture=[7000]*5 + [10000, 1000000])
    with patch('project_cuda._measure_graph', return_value=slow) as probe:
        cu.reset_mock()
        graph, cost = select(4, retune=True)
        assert not graph and cost.graph_wins == 5 and cost.min_graph_uses == 5
        assert cost.median_min_graph_uses == 4 and cost.estimated_us['graph'] < cost.estimated_us['direct']
        cu.cuStreamBeginCapture_v2.assert_not_called()
        graph, cost = select(5)
        assert graph and cost.cached and cost.graph_wins == 6
        probe.assert_called_once()
        # Two warm replays lose or tie even at unlimited reuse.
        probe.return_value = dict(times, graph=[7000]*5 + [10000, 11000])
        cu.reset_mock()
        for retune in (True, False):
            graph, cost = select(10**9, retune=retune)
            assert not graph and cost.min_graph_uses is None and cost.graph_wins == 5
            assert cost.median_min_graph_uses == 4
        cu.cuStreamBeginCapture_v2.assert_not_called()

    # A rejected capture falls back once. A failed replay must still be reported.
    cu.reset_mock()
    cu.cuStreamBeginCapture_v2.return_value = 42
    with up.resident(a.weights, graph=AutoGraph(10)) as run:
        run(x)
        run(x)
        assert 'driver error 42' in run.graph_fallback and not run.graph
        cu.cuStreamBeginCapture_v2.assert_called_once()
    cu.cuStreamBeginCapture_v2.return_value = 0
    cu.cuGraphLaunch.return_value = 43
    with up.resident(a.weights, graph=AutoGraph(10)) as run:
        with test.assertRaisesRegex(RuntimeError, 'driver error 43'):
            run(x)
        assert not run.graph and run.comparison is None
    cu.reset_mock()
    cu.cuGraphLaunch.return_value = 0

    def corrupt_replay(out, ptr, size):
        out[0] = 1 if cu.cuGraphLaunch.called else 0
        return 0

    cu.cuMemcpyDtoH_v2.side_effect = corrupt_replay
    with up.resident(a.weights, graph=AutoGraph(10)) as run:
        with test.assertRaisesRegex(RuntimeError, 'incorrect first graph'):
            run(x)
        assert not run.graph and run.comparison is None
    cu.cuMemcpyDtoH_v2.side_effect = None
    del cu.cuGraphLaunch
    cu.reset_mock()
    with up.resident(a.weights, graph=AutoGraph(10)) as run:
        run(x)
        assert 'lacks graph' in run.graph_fallback and not run.graph
        cu.cuLaunchKernel.assert_called_once()
        cu.cuStreamBeginCapture_v2.assert_not_called()


def graph_profiles(tmp):
    test = TestCase()
    gpu = mock_device()
    gpu.identity = lambda: dict(uuid='offline', driver=gpu.version)
    cu = gpu.cu
    plan = Projection(gpu, 2, 2, 'FP32', 'FP32', 'thread', 128, 'ptx', {}, False, tmp/'p', tmp)
    layer = Layer(plan, (C.c_float*4)(1, 2, 3, 4))
    x = (C.c_float*2)(2, 3)
    profile = tmp/'offline.json'
    for opts in (dict(retune=True), dict(profile_out=profile)):
        with test.assertRaisesRegex(ValueError, 'profile_in'):
            AutoGraph(2, profile_in=profile, **opts)

    times = dict(direct=[10000]*7, graph=[7000]*7, first=[9000]*7, capture=[7000]*7)
    with patch('project_cuda._measure_graph', return_value=times) as probe:
        for cached in (False, True):
            with resident_chain(layer, layer, graph=AutoGraph(3, profile_out=profile)) as run:
                run.upload(x)
                run.launch(2)
                assert run.comparison.cached == cached and run.comparison.profile_path == profile
                assert not run.graph
        probe.assert_called_once()
    original = profile.read_bytes()
    fresh = replace(layer, plan=replace(plan, cache_dir=tmp/'unused'), weights=(C.c_float*4)())
    with patch('project_cuda._measure_graph', side_effect=AssertionError('unexpected probe')):
        for uses, replay in ((3, False), (4, True)):
            with resident_chain(fresh, fresh, graph=AutoGraph(uses, profile_in=profile)) as run:
                assert run.graph == replay and run.comparison.cached
                assert run.comparison.count == 2 and run.comparison.min_graph_uses == 4
                cu.reset_mock()
                run.upload(x)
                with test.assertRaisesRegex(ValueError, 'requires count=2'):
                    run.launch()
                run.launch(2)
                run.read()
                cu.cuStreamBeginCapture_v2.assert_not_called()
                assert cu.cuGraphLaunch.call_count == (2 if replay else 0)
                assert cu.cuLaunchKernel.call_count == (0 if replay else 4)
                assert cu.cuCtxSynchronize.call_count == 1
                assert cu.cuMemcpyDtoH_v2.call_count == cu.cuMemcpyHtoD_v2.call_count == 1
        assert not (tmp/'unused').exists() and original == profile.read_bytes()

        def reject(reason, first=layer):
            with test.assertRaisesRegex(ValueError, reason):
                with resident_chain(first, layer, graph=AutoGraph(4, profile_in=profile)):
                    raise AssertionError('profile accepted during setup')

        reject('ptx', replace(layer, plan=replace(plan, ptx='changed')))
        reject('steps', replace(layer, plan=replace(plan, threads=64)))
        gpu.version += 1
        reject('gpu')
        gpu.version -= 1
        record = json.loads(original)
        record['samples_ns']['graph'][0] += 1
        profile.write_text(json.dumps(record))
        reject('checksum')
        profile.unlink()
        reject('cannot read')

    # A failed export must leave a previously published file intact.
    profile.write_bytes(original)
    cu.cuStreamBeginCapture_v2.return_value = 42
    with plan.resident(layer.weights, graph=AutoGraph(4, retune=True, profile_out=profile)) as run:
        with test.assertRaisesRegex(RuntimeError, 'cannot export'):
            run(x)
    assert profile.read_bytes() == original
    with resident_chain(layer, layer, graph=AutoGraph(4, profile_in=profile)) as run:
        assert not run.graph and 'driver error 42' in run.graph_fallback
        run.upload(x)
        run.launch(2)


def launch_sequence(tmp, gpu):
    add = compile_ptx(tmp/'add.ptx', """#include "cf_cuda.h"
        void add(int *x, int *tmp, int n) {
            unsigned i=__cf_tid();
            if (i<n) tmp[i]=x[i]+1;
        }""")
    double = compile_ptx(tmp/'double.ptx', """#include "cf_cuda.h"
        void twice(int *tmp, int *x) {
            unsigned i=__cf_tid();
            x[i]=tmp[i]*2;
        }""")
    if not gpu:
        return
    data = (C.c_int * 64)(*range(64))
    scratch = (C.c_int * 65)()
    steps = [(add, [(0, 0), (1, 4), 64], 1, 128),
             (double, [(1, 4), (0, 0)], 2, 32)]
    gpu.run_sequence(steps, [data, scratch], repeat=lambda launch: launch(2), readback=[0])
    # One initial pass and two repeats, each computing (x + 1) * 2.
    assert list(data) == [8*i + 14 for i in range(64)]
    assert not any(scratch)
    with gpu.session() as session:
        x = session.empty(type(data))
        temp = session.empty(type(scratch))
        # Stage two sees the same allocation in a different argument position.
        stages = [([steps[0]], [x, temp]),
                  ([(double, [(0, 4), (1, 0)], 2, 32)], [temp, x])]
        for graph in (False, True) if gpu.supports_graphs else (False,):
            x.write(data)
            before = bytes(data)
            launch = session.prepare_chain(stages, graph=graph)
            assert bytes(x.read(data)) == before  # Capture alone must not execute a pass.
            for offset in (10, -20):
                x.write((C.c_int*64)(*(i+offset for i in range(64))))
                launch(2)
                assert list(x.read(data)) == [4*(i+offset)+6 for i in range(64)]


def e4m3(tmp, gpu):
    source = """#include "cf_cuda.h"
    void convert(float *out) {
        unsigned i=__cf_tid();
        out[i]=cf_cuda_from_e4m3(i);
    }"""
    bad = subprocess.run([CF, '--gpu=cuda', '-I'+str(ROOT/'include'), '-e', source,
                          '-o', tmp/'bad.ptx'], capture_output=True, text=True)
    assert bad.returncode and 'cf_cuda_from_e4m3 requires --gpu-sm' in bad.stderr
    for sm in (100, 110, 120):
        ptx = compile_ptx(tmp/f'e4m3-{sm}.ptx', source, f'--gpu-sm={sm}a')
        assert 'cvt.rn.f16x2.e4m3x2' in ptx and 'cvt.f32.f16' in ptx
        if not gpu or gpu.sm != sm or gpu.version < 13000:
            continue
        out = (C.c_float * 256)()
        gpu.run(ptx, [out], [(0, 0)], 2, 128)
        for i, actual in enumerate(out):
            if (i & 127) == 127:
                assert math.isnan(actual), i
                continue
            exp, mant = divmod(i & 127, 8)
            value = (8+mant)*2.**(exp-10) if exp else mant/512.
            expected = -value if i & 128 else value
            assert struct.pack('<f', actual) == struct.pack('<f', expected), i
        print(f'sm_{sm}a E4M3 to FP32 passed all 256 codes')


def blackwell(tmp, gpu):
    source = """#include "cf_cuda.h"
    void fp4(unsigned long long *out) {
        unsigned i=__cf_tid();
        out[2*i]=cf_cuda_unpack_e2m1x4(i);
        out[2*i+1]=cf_cuda_scaled_e2m1x4(i,i%127);
    }"""
    bad = subprocess.run([CF, '--gpu=cuda', '-I'+str(ROOT/'include'), '-e', source,
                          '-o', tmp/'bad.ptx'], capture_output=True, text=True)
    assert bad.returncode and '--gpu-sm' in bad.stderr
    for sm in (100, 110, 120):
        ptx = compile_ptx(tmp/f'fp4-{sm}.ptx', source, f'--gpu-sm={sm}a')
        assert f'.target sm_{sm}a' in ptx and 'cvt.rn.f16x2.e2m1x2' in ptx
        assert 'cvt.rn.f16x2.e4m3x2' in ptx and 'prmt.' not in ptx
        if not gpu or gpu.sm != sm or gpu.version < 13000:
            continue
        out = (C.c_uint16 * (65536*8))()
        gpu.run(ptx, [out], [(0, 0)], 512, 128)
        mag = (0., .5, 1., 1.5, 2., 3., 4., 6.)
        for i in range(65536):
            exp, mant = divmod(i % 127, 8)
            scale = (8+mant)*2.**(exp-10) if exp else mant/512.
            for j in range(4):
                v = i >> (4*j)
                value = mag[v & 7] * (-1 if v & 8 else 1)
                for k, x in enumerate((value, value*scale)):
                    bits, = struct.unpack('<H', struct.pack('<e', x))
                    assert out[8*i+4*k+j] == bits, (i, j, k)
        print(f'sm_{sm}a native and scaled E2M1 passed')


def nvfp4_matrix(tmp, gpu):
    sm = gpu.sm if gpu and gpu.sm in (100, 110, 120) else 110
    ptx = compile_ptx(tmp/'nvfp4.ptx', ROOT/'examples/gpu/nvfp4_tile.c', f'--gpu-sm={sm}a')
    assert 'mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32' in ptx
    assert '.local' not in ptx and 'ld.v4' not in ptx and 'st.v4' not in ptx
    if not gpu or gpu.sm != sm or gpu.version < 13000:
        return
    for rows in (1, 23, 31, 64):
        check_nvfp4(gpu, ptx, rows, 512)
    print('NVFP4 weight-only, FP16 MMA, register accumulation and tails passed')


def check_nvfp4(gpu, ptx, rows, k):
    x = (C.c_float*(8*k))(*((i*37 % 13)-6 for i in range(8*k)))
    w = (C.c_uint8*(rows*k//2))(*((i*23+i//17) % 256 for i in range(rows*k//2)))
    scales = (C.c_uint8*(rows*k//16))(*(48+(i*19 % 24) for i in range(rows*k//16)))
    out = (C.c_float*(8*rows+2))()
    out[0] = out[-1] = -999
    gpu.run(ptx, [x, w, scales, out], [(0, 0), (1, 0), (2, 0), (3, 4), rows, k], 2, 64)
    assert out[0] == out[-1] == -999
    mag = (0., .5, 1., 1.5, 2., 3., 4., 6.)
    for r in range(rows):
        for t in range(8):
            ref = 0.
            for j in range(k):
                i = r*k+j
                v = w[i//2] >> (4*(i % 2))
                e, m = divmod(scales[i//16], 8)
                ref += x[t*k+j] * mag[v & 7] * (-1 if v & 8 else 1) * (8+m)*2.**(e-10)
            assert out[1+t*rows+r] == ref, (r, t, out[1+t*rows+r], ref)


def chapel_formats(tmp, gpu):
    """Run all nine storage combinations with odd extents and exact inputs."""
    rows, cols, batch = 7, 37, 3
    x = [(i % 7) - 3 for i in range(cols * batch)]
    w = [(i % 11) - 5 for i in range(cols * rows)]
    expected = [sum(x[t*cols+i] * w[r*cols+i] for i in range(cols))
                for t in range(batch) for r in range(rows)]

    def encode(values, fmt):
        if fmt == 'FP32':
            return (C.c_float * len(values))(*values)
        def bits(v):
            if fmt == 'BF16':
                return struct.unpack('<I', struct.pack('<f', v))[0] >> 16
            return struct.unpack('<H', struct.pack('<e', v))[0]
        return (C.c_uint16 * len(values))(*map(bits, values))

    for xf in ('FP32', 'FP16', 'BF16'):
        for wf in ('FP32', 'FP16', 'BF16'):
            flags = ['--gpu-auto-loop', '-sinputFormat=' + xf, '-sweightFormat=' + wf]
            ptx = compile_ptx(tmp/'matrix.ptx', ROOT/'examples/chapel/project_batch.chpl', *flags)
            vector = compile_ptx(tmp/'vector.ptx', ROOT/'examples/chapel/project.chpl',
                                 *flags, f'-sfixedCols={cols}', '-sunroll')
            assert 'shfl.sync' not in vector and vector.count('fma.rn.f32') == cols
            if gpu:
                y = (C.c_float * len(expected))()
                gpu.run(ptx, [encode(x, xf), encode(w, wf), y],
                        [(0, 0), (1, 0), (2, 0), rows, cols, batch], 1, 64)
                assert list(y) == expected, (xf, wf, list(y), expected)
                # Fewer threads than rows exercises accumulator reset.
                v = (C.c_float * rows)()
                gpu.run(vector, [encode(x[:cols], xf), encode(w, wf), v],
                        [(0, 0), (1, 0), (2, 0), rows, cols], 1, 4)
                assert list(v) == expected[:rows], (xf, wf, list(v), expected[:rows])
    if gpu:
        print('All nine Chapel input and weight formats passed for matrix and unrolled vector')


def chapel_schedule(tmp, gpu):
    for lanes in (4, 8, 16):
        ptx = compile_ptx(tmp/'group.ptx', ROOT/'examples/chapel/project.chpl',
                          '--gpu-auto-loop', f'--gpu-row-lanes={lanes}')
        assert ptx.count('shfl.sync.bfly.b32') == lanes.bit_length()-1
        assert f'shl.b32 %t3, {(1 << lanes)-1}, %t2;' in ptx
        if gpu:
            rows, cols = 139, 37
            x = (C.c_float * cols)(*range(cols))
            w = (C.c_float * (rows*cols))(*(i//cols+1 for i in range(rows*cols)))
            for threads in (64, 63):
                y = (C.c_float * rows)()
                gpu.run(ptx, [x, w, y], [(0, 0), (1, 0), (2, 0), rows, cols], 1, threads)
                assert list(y) == [sum(range(cols))*(i+1) for i in range(rows)]
    # FP32 serial addition loses the first unit, while the warp tree
    # cancels the two large terms before adding the two units together.
    rows = 139
    for fmt, limit, one in [('FP32', 16, 1.), ('FP16', 32, 0x3c00), ('BF16', 32, 0x3f80)]:
        ptx = compile_ptx(tmp/'auto.ptx', ROOT/'examples/chapel/project.chpl',
                          '--gpu-auto-loop', '--gpu-schedule=auto', '-sweightFormat=' + fmt)
        if not gpu:
            continue
        weight = C.c_float if fmt == 'FP32' else C.c_uint16
        for cols in (0, limit, limit+1, 73):
            x = (C.c_float * max(cols, 4))(2**24, 1, -2**24, 1)
            w = (weight * max(1, rows*cols))(*([one] * (rows*cols)))
            for threads in (64, 63):
                y = (C.c_float * rows)(*([math.nan] * rows))
                gpu.run(ptx, [x, w, y], [(0, 0), (1, 0), (2, 0), rows, cols], 1, threads)
                expected = 0 if not cols else 2 if cols > limit and threads == 64 else 1
                assert list(y) == [expected]*rows, (fmt, cols, threads, list(y)[:4])
    if gpu:
        print('Chapel automatic CUDA schedules, cutoffs and partial warps passed')


def native_package(tmp, path, *args, data=b'', failure=None):
    result = subprocess.run([tmp/'cuda-package', path, *map(str, args)], cwd=path.parent,
                            env=dict(os.environ, PATH='', PYTHONPATH=''), input=data,
                            capture_output=True, timeout=90)
    if failure:
        assert result.returncode == 1 and failure in result.stderr, result.stderr[-500:]
    else:
        assert result.returncode == 0, result.stderr[-500:]
    return result


def native_vector_selection(tmp, gpu, plan):
    path = tmp/'vector-package.json'
    save_package(path, plan)
    legacy = json.loads(path.read_bytes())['package']
    record = legacy['plans'][0]
    assert record.pop('selection') == 'paired-v1'
    # A legacy deployment can lack the warp PTX now preferred at this width.
    record['key']['cols'] = 17
    record['samples_ns']['thread-256'] = [75]*5+[100, 120]
    project_cuda._write_json(path, dict(package=legacy, checksum=project_cuda._digest(legacy)))
    snapshot = path.read_bytes()
    with patch('project_cuda.Device', return_value=gpu):
        old, = project_cuda.load_package(path).plans
    assert old.schedule == 'thread' and old.threads == 256 and old.comparison is None
    assert native_package(tmp, path).stdout.splitlines()[1] == b'16 17 1 thread 256 row_major'
    save_package(path, old)
    assert path.read_bytes() == snapshot
    record['selection'] = 'paired-v1'
    project_cuda._write_json(path, dict(package=legacy, checksum=project_cuda._digest(legacy)))
    native_package(tmp, path, failure=b'missing selected PTX')

    profile = tmp/'vector-profile.json'
    for trials, expected in (([75]*5+[100, 120], b'warp 128'), ([75]*6+[120], b'thread 256')):
        record['samples_ns']['thread-256'] = trials
        project_cuda._save(profile, record['key'], record['samples_ns'])
        with patch('project_cuda.Device', return_value=gpu):
            current = compile_projection(16, 17, cache_dir=tmp/'native', profile_in=profile)
            save_package(path, current)
            restored, = project_cuda.load_package(path).plans
        assert restored.comparison == current.comparison
        assert native_package(tmp, path).stdout.splitlines()[1] == b'16 17 1 ' + expected + b' row_major'


def native_specialized_vectors(tmp, gpu):
    # Force each specialized path with real PTX. Exercise its actual launch
    # on CUDA even if the device's natural timings favor a different path.
    device = gpu or mock_device()
    if not gpu:
        device.identity = lambda: dict(uuid='ab'*16, driver=12000, sm=90, name='test')
    path = tmp/'specialized.json'
    for cols, kernel, schedule, kind in (
            (17, 'fixed-thread', 'thread', 'fixed'),
            (33, 'fixed-warp', 'warp', 'fixed'),
            (32, 'unrolled-thread', 'thread', 'unrolled')):
        names = project_cuda._vector_samples(project_cuda.vector_sources(cols))
        samples = {name: [100]*7 for name in names}
        samples[kernel+'-64'] = [70]*6+[115]
        with patch('project_cuda.Device', return_value=device), \
                patch('project_cuda.measure_projections', return_value=samples):
            plan = compile_projection(13, cols, weights='BF16', features='FP16', specialize=True,
                                      cache_dir=tmp/'variants', retune=True)
            save_package(path, plan)
            restored, = project_cuda.load_package(path).plans
        assert restored.specialization == kind and restored.fixed_cols == cols
        assert restored.steps == plan.steps and len(plan.median_us) == (15 if cols <= 32 else 12)
        expected = f'13 {cols} 1 {schedule} 64 row_major {kind}'
        assert native_package(tmp, path).stdout.decode().splitlines()[1] == expected
        if gpu:
            w = (C.c_uint16*(13*cols))()
            for i in range(13):
                w[i*cols+cols-1-i] = 0x3f80
            x = (C.c_uint16*cols)(*[0x3c00 if i%2 else 0 for i in range(cols)])
            other = (C.c_uint16*cols)(*[0 if v else 0x3c00 for v in x])
            y, z = restored(x, w), restored(other, w)
            assert list(y) == [(cols-1-i)%2 for i in range(13)] and list(z) == [1-v for v in y]
            result = native_package(tmp, path, 0, 2, -2, data=bytes(w)+bytes(x)+bytes(other))
            assert result.stdout == bytes(y)+bytes(z)
    original = path.read_bytes()
    for change in (lambda p: p.pop('selection'), lambda p: p.update(weight_uses=2),
                   lambda p: p['key'].update(cols=33), lambda p: p['samples_ns'].pop('fixed-warp-256')):
        bad = json.loads(original)['package']
        change(bad['plans'][0])
        project_cuda._write_json(path, dict(package=bad, checksum=project_cuda._digest(bad)))
        native_package(tmp, path, failure=b'invalid plan')
        with patch('project_cuda.Device', return_value=device), TestCase().assertRaises(ValueError):
            project_cuda.load_package(path)


def native_layout_selection(tmp, gpu, original):
    path = tmp/'layout-package.json'
    # Older packages contain only the median winner. Keep that PTX usable
    # even when the new policy would need a different kernel.
    legacy = json.loads(original)['package']
    record = legacy['plans'][1]
    del record['selection']
    record['key']['version'] = 3
    record['samples_ns']['packed-separate'] = [75]*4 + [200]*3
    project_cuda._write_json(path, dict(package=legacy, checksum=project_cuda._digest(legacy)))
    snapshot = path.read_bytes()
    with patch('project_cuda.Device', return_value=gpu):
        restored = project_cuda.load_package(path)
    down = restored.plans[1]
    assert down.packed and down.schedule == 'separate' and down.separate_wins == 4
    assert native_package(tmp, path).stdout.splitlines()[2] == b'8 16 1 separate 128 packed'
    save_package(path, *restored.plans)
    assert path.read_bytes() == snapshot
    record['selection'] = 'paired-v1'
    project_cuda._write_json(path, dict(package=legacy, checksum=project_cuda._digest(legacy)))
    native_package(tmp, path, failure=b'missing selected PTX')
    with patch('project_cuda.Device', return_value=gpu), TestCase().assertRaisesRegex(ValueError, 'missing selected PTX'):
        project_cuda.load_package(path)

    # V3 measured packing separately. Its median packing fee is paid
    # after five calls. The sixth paired fee in V4 needs one more use.
    profile = tmp/'layout-profile.json'
    for version, split, fees, uses, expected in (
            (4, [75]*5+[200]*2, [100]*7, 1000, b'fused 128 row_major'),
            (4, [75]*7, [100]*5+[125, 250], 5, b'fused 128 row_major'),
            (4, [75]*7, [100]*5+[125, 250], 6, b'separate 128 packed'),
            (3, [75]*7, [100]*5+[125, 250], 5, b'separate 128 packed')):
        samples = {**record['samples_ns'], 'packed-separate': split, 'pack': fees}
        project_cuda._save(profile, dict(record['key'], version=version), samples)
        with patch('project_cuda.Device', return_value=gpu):
            down = compile_residual(8, 16, 1, use_bias=False, activation='RELU',
                                    weight_uses=uses, cache_dir=tmp/'native', profile_in=profile)
        save_package(path, down)
        assert native_package(tmp, path).stdout.splitlines()[1] == b'8 16 1 ' + expected

    fixed = dict(fused=[100]*7, separate=[75]*5+[100, 200])
    with patch('project_cuda.Device', return_value=gpu), \
            patch('project_cuda.measure_fusion', return_value=fixed):
        down = compile_residual(8, 16, 1, use_bias=False, activation='RELU', packed=True,
                                cache_dir=tmp/'native')
    save_package(path, down)
    assert native_package(tmp, path).stdout.splitlines()[1] == b'8 16 1 fused 128 packed'


def chapel_native_reader(tmp):
    subprocess.run(['make', '-s', 'build/chapel_cuda_native'], cwd=ROOT, check=True)
    subprocess.run(['cc', '-std=c99', '-O2', '-Wall', '-Wextra', '-Werror', '-Iinclude',
                    'tests/backends/gpu/cuda_package_probe.c', 'build/libcf_cuda_package.a',
                    '-ldl', '-o', tmp/'cuda-package'], cwd=ROOT, check=True)
    # Real PTX, deterministic timings, no CUDA driver needed. Test a vector
    # tie and the exact boundary where packing starts to pay for itself.
    gpu = mock_device()
    gpu.sm = 90
    gpu.identity = lambda: dict(uuid='ab'*16, driver=12000, sm=90, name='test')
    vector = {name: [100]*7 for name in project_cuda.VECTOR_SAMPLES}
    fusion = {name: [100]*7 for name in project_cuda.LAYOUT_SAMPLES}
    fusion['packed-separate'] = [75]*6 + [200]
    path = tmp/'native.json'
    with patch('project_cuda.Device', return_value=gpu), \
            patch('project_cuda.measure_projections', return_value=vector), \
            patch('project_cuda.measure_fusion', return_value=fusion):
        up = compile_projection(16, 8, cache_dir=tmp/'native', specialize=False)
        for uses, expected in [(4, 'fused 128 row_major'), (5, 'separate 128 packed')]:
            down = compile_residual(8, 16, 1, use_bias=False, activation='RELU',
                                    weight_uses=uses, cache_dir=tmp/'native')
            save_package(path, up, down, up)
            output = native_package(tmp, path).stdout.decode().splitlines()
            assert output == ['3 0 0', '16 8 1 thread 128 row_major',
                              '8 16 1 ' + expected, '16 8 1 thread 128 row_major'], output
    original = path.read_bytes()

    def reject(change, reason, checksum=True):
        record = json.loads(original)
        change(record['package'])
        if checksum:
            record['checksum'] = project_cuda._digest(record['package'])
        path.write_text(json.dumps(record))
        native_package(tmp, path, failure=reason)

    reject(lambda p: p['plans'].pop(), b'checksum', False)
    reject(lambda p: p['ptx'].popitem(), b'missing selected PTX')
    reject(lambda p: p['ptx'].update({next(iter(p['ptx'])): 'bad'}), b'digest')
    reject(lambda p: p['plans'][1]['samples_ns']['pack'].pop(), b'timings')
    reject(lambda p: p['plans'][0]['key'].update(cols=True), b'invalid plan')
    reject(lambda p: p['plans'][0]['key']['gpu'].update(sm=80), b'invalid plan')
    reject(lambda p: p['plans'][0].update(selection='unknown'), b'invalid plan')
    reject(lambda p: p['plans'][1].update(selection='unknown'), b'invalid plan')
    with patch('project_cuda.Device', return_value=gpu), TestCase().assertRaisesRegex(ValueError, 'selection'):
        project_cuda.load_package(path)

    native_vector_selection(tmp, gpu, up)
    native_layout_selection(tmp, gpu, original)
    path.write_bytes(original[:100])
    native_package(tmp, path, failure=b'JSON')
    # Keep both hosts' timings under the same graph key. The C loader
    # must honor a native direct choice even when Python selects a graph.
    times = dict(direct=[10]*7, graph=[7]*7, first=[9]*7, capture=[7]*7)
    w, x = (C.c_float*128)(), (C.c_float*8)()
    with patch('project_cuda._measure_graph', return_value=times):
        with up.resident(w, graph=AutoGraph(5)) as run:
            run(x)
            cost = run.comparison
            assert run.graph and cost.min_graph_uses == 4
    with TestCase().assertRaisesRegex(ValueError, 'native'):
        cost.with_native_samples(dict(times, first=[1]))
    maximum = 2**63 - 1
    for native, threshold, wins in (
            (dict(times, direct=[7]*7), None, 0),
            (dict(times, direct=[8]*7), 10, 0),
            (dict(times, direct=[10]*5+[7, 6]), None, 5),
            # Identical individual medians, different pairings. Only the
            # first case concentrates both slow measurements in one trial.
            (dict(times, first=[9]*6+[19], capture=[7]*6+[17]), 4, 6),
            (dict(times, first=[9]*6+[19], capture=[17]+[7]*6), 7, 5),
            # Six paired wins cannot overrule a tie at the medians.
            (dict(direct=[2]*3+[3]+[4]*3, graph=[1]*3+[3]*4,
                  first=[1]*7, capture=[1]*7), None, 6),
            # Exact integer comparison near the unsigned 64-bit limit.
            (dict(direct=[2]*7, graph=[1]*7, first=[maximum]*7, capture=[maximum]*7),
             2**64 - 2, 0)):
        native['direct'] = native['direct'].copy()
        calibrated = cost.with_native_samples(native)
        native['direct'][0] = 0
        estimate = calibrated.native_cost(5)
        assert estimate.min_graph_uses == threshold and estimate.graph_wins == wins
        save_package(path, up, graph=calibrated)
        original = path.read_bytes()
        assert native_package(tmp, path).stdout.splitlines()[0] == f'1 1 {threshold or 0}'.encode()
        with patch('project_cuda.Device', return_value=gpu):
            bundle = project_cuda.load_package(path)
        with bundle.plans[0].resident(w, graph=bundle.graph(5)) as restored:
            assert restored.graph and restored.comparison.native_cost(5).min_graph_uses == threshold
            save_package(path, *bundle.plans, graph=restored.comparison)
        assert path.read_bytes() == original
    for name in ('samples_ns', 'native_samples_ns'):
        reject(lambda p: p['graph'][name]['first'].pop(), b'graph profile')
        with patch('project_cuda.Device', return_value=gpu), TestCase().assertRaisesRegex(ValueError, 'timings'):
            project_cuda.load_package(path)
    print('Native Chapel package validation, schedule ties and packing threshold passed')


def chapel_vector_cli(tmp):
    cmd = [sys.executable, ROOT/'bench/chapel_cuda_specialization.py', '--compare-policies',
           '--rows', '131', '--cols', '16', '17', '--weights', 'FP32', '--repeats', '2',
           '--runs', '2', '--cache-dir', tmp/'policies']
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=90)
    assert not result.returncode, result.stderr[-500:]
    rows = list(csv.DictReader(result.stdout.splitlines()))
    assert [(r['run'], r['cols']) for r in rows] == [('1', '16'), ('1', '17'), ('2', '16'), ('2', '17')]
    for row in rows:
        plan = compile_projection(131, int(row['cols']), repeats=2, cache_dir=tmp/'policies', specialize=False)
        assert plan.cached and row['paired'] == f'{plan.schedule}-{plan.threads}'
        samples = json.loads(plan.profile_path.read_bytes())['samples_ns']
        assert row['median'] == min(samples, key=lambda k: (sorted(samples[k])[3], k))
        assert row['auto_schedule'] == plan.comparison.auto_schedule
        for name, times in samples.items():
            assert times == [int(row[f'{name.replace("-", "_")}_ns{i}']) for i in range(7)]
        for i in range(7):
            for policy in ('auto', 'median', 'paired'):
                assert int(row[f'fresh_{policy}_ns{i}']) > 0
            if row['median'] == row['paired']:
                assert row[f'fresh_median_ns{i}'] == row[f'fresh_paired_ns{i}']

    cmd = [sys.executable, ROOT/'bench/chapel_cuda_specialization.py', '--compare-specializations',
           '--rows', '131', '--cols', '32', '33', '--weights', 'BF16', '--repeats', '2',
           '--runs', '2', '--cache-dir', tmp/'policies']
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=90)
    assert not result.returncode, result.stderr[-500:]
    rows = list(csv.DictReader(result.stdout.splitlines()))
    assert [(r['run'], r['cols']) for r in rows] == [('1', '32'), ('1', '33'), ('2', '32'), ('2', '33')]
    for row in rows:
        plan = compile_projection(131, int(row['cols']), weights='BF16', repeats=2, cache_dir=tmp/'policies')
        assert plan.cached and row['specialization'] == plan.specialization
        assert bool(row['unrolled']) == (row['cols'] == '32')
        for kind, name in plan.comparison.candidates.items():
            assert row[kind] == name
            ns = sorted(int(row[f'fresh_{kind}_ns{i}']) for i in range(7))
            assert ns[0] > 0 and ns[3]/2/1000 == float(row[f'fresh_{kind}_us'])
            if kind != 'dynamic':
                assert int(row[kind+'_wins']) == plan.comparison.specialization_wins[kind]
        if not row['unrolled']:
            assert not row['unrolled_thread_64_ns0'] and not row['fresh_unrolled_us']


def chapel_shared_grid(tmp, gpu):
    for width in (64, 128):
        ptx = compile_ptx(tmp/'shared.ptx', ROOT/'examples/chapel/shared_delta.chpl',
                          '--gpu-auto-loop', f'-swidth={width}')
        if gpu:
            for blocks in (1, 2, 7):
                n = width*3+9
                x = (C.c_float*n)(*range(n))
                y = (C.c_float*n)()
                gpu.run(ptx, [x, y], [(0, 0), (1, 0), n], blocks, width)
                assert list(y) == [i % width for i in range(n)]
    if gpu:
        print('Chapel block scratch, uniform barriers and partial tiles passed')


def chapel_resident(gpu):
    if not gpu or not sys.platform.startswith('linux'):
        return
    args = [CF, '--gpu=cuda', '--gpu-auto-loop', '--gpu-run']
    mixed = ('proc main() {on here.gpus[0] {const D={0..<17}; var a:[D] int; var b:[D] real; '
             'forall i in D do a[i]+=i; foreach i in D do b[i]=a[i]:real; '
             'writeln(a[15]); writeln(b[16]);}}')
    split = mixed.replace('forall', '@gpu.blockSize(64) forall').replace(
        'foreach', '@gpu.blockSize(128) foreach')
    chain = """on here.gpus[0] {
        const D = {0..<131};
        var a,b,c,z: [D] int(32);
        @gpu.blockSize(32) forall i in D do a[i] = i:int(32);
        foreach j in D do b[j] = a[j]+1:int(32);
        @gpu.blockSize(64) foreach k in D do b[k] += a[k];
        @gpu.blockSize(32) forall m in D do c[m] = b[m]+a[m]+z[m];
        writeln(c[130]); writeln(z[1]);
    }"""
    for src, output, stats in (
        ([ROOT/'examples/chapel/resident.chpl'], '390', '1 resident array, 1 launch, 4 bytes'),
        (['--lang=chpl', '-e', mixed], '15\n16', '2 resident arrays, 1 launch, 16 bytes'),
        (['--lang=chpl', '-e', split], '15\n16', '2 resident arrays, 2 launches, 16 bytes'),
        (['--lang=chpl', '-e', chain], '391\n0', '4 resident arrays, 3 launches, 8 bytes'),
    ):
        result = subprocess.run([*args, *src], check=True, text=True, capture_output=True,
                                env=dict(os.environ, PATH=''), timeout=30)
        assert result.stdout.strip() == output, result
        assert stats in result.stderr, result
    print('Chapel GPU locale buffer reuse and scalar readback passed')


def chapel_rectangular_grid(tmp, gpu):
    ptx = compile_ptx(tmp/'transpose.ptx', ROOT/'examples/chapel/transpose.chpl', '--gpu-auto-loop')
    if not gpu:
        return
    rows, cols = 13, 37
    values = (C.c_float*(rows*cols))(*range(rows*cols))
    out = (C.c_float*(rows*cols+2))(*([-1]*(rows*cols+2)))
    for blocks, threads in ((1, 64), (8, 128)):
        gpu.run(ptx, [values, out], [(0, 0), (1, 4), rows, cols], blocks, threads)
        assert list(out) == [-1] + [j*rows+i for i in range(rows) for j in range(cols)] + [-1]
    # A reversed first axis in a padded column-major destination.
    view = """use CTypes;
        export proc scatter(x: c_ptrConst(real(32)), rows: int(32), cols: int(32),
                            ref y: [0..<rows, 0..<cols] real(32)) {
            forall (i, j) in {0..<rows, 0..<cols} do y[i,j] = x[i*cols+j];
        }"""
    ptx = compile_ptx(tmp/'scatter.ptx', view, '--lang=chapel', '--gpu-auto-loop')
    pitch = rows+2
    expected = [-1]*(cols*pitch)
    out = (C.c_float*len(expected))(*expected)
    for i in range(rows):
        for j in range(cols):
            expected[rows-i+j*pitch] = i*cols+j
    gpu.run(ptx, [values, out], [(0, 0), rows, cols, (1, 0), rows, -1, pitch], 1, 64)
    assert list(out) == expected
    projection = """use CTypes;
        extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
        export proc tile(x: c_ptrConst(real(32)), w: c_ptrConst(uint(16)),
                         rows: int(32), cols: int(32), batch: int(32),
                         ref y: [0..<batch, 0..<rows] real(32)) {
            forall r in 0..<rows do foreach t in 0..<batch do
                y[t,r] = + reduce [i in 0..<cols] (x[t*cols+i] * __builtin_cfabric_bf16(w[r*cols+i]));
        }"""
    if gpu.sm >= 80:
        ptx = compile_ptx(tmp/'tile.ptx', projection, '--lang=chapel', '--gpu-auto-loop',
                          '--gpu-tensor-cores')
        x = (C.c_float*48)(*range(48))
        w = (C.c_uint16*(rows*16))(*([0x3f80]*(rows*16)))
        out = (C.c_float*(pitch*3))(*([-1]*(pitch*3)))
        gpu.run(ptx, [x, w, out], [(0, 0), (1, 0), rows, 16, 3, (2, 0), 1, pitch, 1], 1, 64)
        assert list(out) == sum(([-1]+[sum(x[t:t+16])]*rows+[-1] for t in (0, 16, 32)), [])
    print('Rectangular Chapel transpose and grid-stride tails passed')


def native_compiler_tuning(tmp, gpu):
    if not gpu or not sys.platform.startswith('linux'):
        return
    root = tmp/'native-compiler'
    root.mkdir()
    src = ROOT/'examples/chapel/project.chpl'
    profile, output = root/'profile.json', root/'winner.ptx'
    base = [CF, '--gpu=cuda', '--gpu-auto-loop']
    env = dict(os.environ, PATH='', PYTHONPATH='', XDG_CACHE_HOME=str(root))

    def tune(*args, source=src, failure=False):
        result = subprocess.run([*base, '--gpu-tune', '--gpu-rows=131', '--gpu-repeats=3',
                                 '--gpu-profile-out='+str(profile), '-o', output, *args, source],
                                capture_output=True, env=env, text=True, timeout=60)
        assert bool(result.returncode) == failure, result.stderr
        return result.stderr

    def replay(source, *opts):
        result = subprocess.run([*base, *opts, '--gpu-profile='+str(profile), source], capture_output=True,
                                env=dict(env, CUDA_VISIBLE_DEVICES=''), check=True)
        assert result.stdout == output.read_bytes()

    cache = root/'cfabric/chapel/native'
    for cols, features, weights in [(8, 'FP16', 'BF16'), (33, 'BF16', 'FP16')]:
        flags = [f'--gpu-cols={cols}', '-sinputFormat='+features, '-sweightFormat='+weights]
        report = tune(*flags)
        assert 'tune: measured' in report and f'candidates={15 if cols == 8 else 12}' in report
        snapshot = profile.read_bytes(), output.read_bytes()
        record = json.loads(snapshot[0])
        assert record['key']['gpu'] == gpu.identity() and record['key']['version'] == 5
        assert all(len(trials) == 7 and min(trials) > 0 for trials in record['samples_ns'].values())
        assert 'selected='+record['selected'] in report
        replay(src)
        plan = compile_projection(131, cols, features=features, weights=weights, repeats=3,
                                  cache_dir=root/'python', profile_in=profile)
        assert plan.ptx.encode() == snapshot[1] and f'blocks={plan.blocks} threads={plan.threads}' in report
        x, w, reference = project_cuda.reference_inputs(131, cols, weights, features)
        assert bytes(plan(x, w)) == reference
        profile.unlink()
        assert 'tune: cache hit' in tune(*flags)
        assert (profile.read_bytes(), output.read_bytes()) == snapshot
    assert len(list(cache.glob('tune-*.json'))) == 2
    cached, = [f for f in cache.glob('tune-*.json') if f.read_bytes() == profile.read_bytes()]
    cached.write_bytes(cached.read_bytes().replace(b'"cols":33', b'"cols":32'))
    assert 'tune: measured' in tune(*flags)
    assert 'tune: cache hit' in tune(*flags)
    assert 'tune: measured' in tune(*flags, '--gpu-retune')
    snapshot = profile.read_bytes(), output.read_bytes()
    assert 'CUDA error' in tune(*flags, '--gpu-device=99999', failure=True)
    assert (profile.read_bytes(), output.read_bytes()) == snapshot

    # A different Chapel export supplies its own axes and no ProjectionConfig.
    custom = root/'dot.chpl'
    custom.write_text('''use CTypes;
        config param specialized = false;
        config param width = 8;
        export proc dot(x: c_ptrConst(real(32)), w: c_ptrConst(real(32)),
                        y: c_ptr(real(32)), rows: int(32), cols: int(32)) {
            forall row in 0..<rows {
                const base = row * cols;
                y[row] = + reduce [i in 0..<(if specialized then width else cols)]
                    (x[i] * w[base + i]);
            }
        }
    ''')
    flags = ['--gpu-cols=8', '--gpu-schedule=warp', '--gpu-tune-param=specialized=false,true',
             '--gpu-cache='+str(root/'custom')]
    report = tune(*flags, '--gpu-tune-param=width=8', source=custom)
    assert 'candidates=6' in report and 'schedule=warp' in report
    key = json.loads(profile.read_bytes())['key']
    assert key['version'] == 6 and key['params'] == [['specialized=false', 'width=8'],
                                                     ['specialized=true', 'width=8']]
    replay(custom)
    snapshot = profile.read_bytes(), output.read_bytes()
    # Candidate 2 omits the last element. Keep both previous outputs and the cache.
    failure = tune(*flags, '--gpu-tune-param=width=7,8', source=custom, failure=True)
    assert 'verification failed for case2' in failure
    assert (profile.read_bytes(), output.read_bytes()) == snapshot
    assert len(list((root/'custom').glob('tune-*.json'))) == 1
    assert 'tune: cache hit' in tune(*flags, '--gpu-tune-param=width=8', source=custom)
    custom.write_text(custom.read_text().replace("config param specialized",
        "@tune(false, true) config param specialized").replace("config param width",
        "@cfabric.tune(8) config param width"))
    automatic = ['--gpu-cols=8', '--gpu-schedule=warp', '--gpu-cache='+str(root/'custom')]
    assert 'tune: cache hit' in tune(*automatic, source=custom)
    assert json.loads(profile.read_bytes())['key'] == key
    replay(custom)
    assert 'candidates=3' in tune(*automatic, '--gpu-tune-param=specialized=true', source=custom)
    replay(custom)
    custom.write_text(custom.read_text().replace("    forall row",
        "    @gpu.blockSize(threads) @gpu.itersPerThread(3) forall row")
        .replace("use CTypes;", "use CTypes; @tune(64, 128, 256) config param threads=128;")
        .replace("@tune(false, true) ", "").replace("@cfabric.tune(8) ", ""))
    report = tune('--gpu-cols=8', source=custom)
    assert 'candidates=3' in report
    record = json.loads(profile.read_bytes())
    assert record['key']['version'] == 7 and record['key']['threads'] == [64, 128, 256]
    assert set(record['samples_ns']) == {'case0-64', 'case1-128', 'case2-256'}
    assert '.reqntid '+record['selected'].split('-')[1]+', 1, 1' in output.read_text()
    replay(custom)
    assert 'cache hit' in tune('--gpu-cols=8', source=custom)
    rows = ROOT/'examples/chapel/tuned_rows.chpl'
    report = tune('--gpu-cols=17', source=rows)
    assert 'candidates=9' in report and '-srowsPerThread=' in report
    replay(rows)
    batch = ROOT/'examples/chapel/project_batch.chpl'
    flags = ['--gpu-cols=17', '--gpu-batch=9']
    report = tune(*flags, source=batch)
    assert 'batch=9' in report and 'candidates=3' in report
    key = json.loads(profile.read_bytes())['key']
    assert key['version'] == 8 and key['batch'] == 9 and key['blockMode'] == 'search'
    assert key['weights'] == 'BF16'
    replay(batch)
    assert 'cache hit' in tune(*flags, source=batch)
    assert 'measured' in tune('--gpu-cols=17', '--gpu-batch=10', source=batch)

    if gpu.identity()['sm'] >= 80:
        for abi in ('buffer', 'inline'):
            mma = ['--gpu-cols=48', '--gpu-batch=9', '--gpu-tensor-cores=packed']
            if abi == 'inline':
                mma.append('--gpu-inline-args')
            report = tune(*mma, source=batch)
            record = json.loads(profile.read_bytes())
            key = record['key']
            assert 'candidates=6' in report and 'schedule=mma' in report
            threads = int(record['selected'].split('-')[-1])
            assert f'blocks={(9*32+threads-1)//threads} threads={threads}' in report
            assert key['version'] == 9 and key['packedMma'] == abi
            assert len(set(key['ptx'].values())) == 2 and b'mma.sync' in output.read_bytes()
            replay(batch)
            assert 'cache hit' in tune(*mma, source=batch)
            assert 'BF16' in tune(*mma, '-sweightFormat=FP16', source=batch, failure=True)

    custom.write_text(batch.read_text().replace('use CTypes;', '''use CTypes;
        @tune(64, 128) config param threads=128;
        @tune(1, 3) config param chunk=1;''').replace(
        'forall row', '@gpu.blockSize(threads) @gpu.itersPerThread(chunk) forall row'))
    flags += ['-M'+str(batch.parent), '-sinputFormat=FP16', '-sweightFormat=FP32']
    report = tune(*flags, source=custom)
    assert 'candidates=4' in report and '-schunk=' in report
    key = json.loads(profile.read_bytes())['key']
    assert key['blockMode'] == 'required' and key['threads'] == [64, 64, 128, 128]
    replay(custom, '-M'+str(batch.parent))
    print('Native compiler tuning, custom axes, verification, cache and offline replay passed')


def chapel_tuning(tmp, gpu):
    if not gpu:
        return
    chapel_vector_cli(tmp)
    for cols, features, weights in [(7, 'FP32', 'BF16'), (37, 'FP16', 'FP32'), (65, 'BF16', 'FP16')]:
        rows = 131
        args = dict(rows=rows, cols=cols, features=features, weights=weights,
                    cache_dir=tmp/'tuning', repeats=2)
        first = compile_projection(**args)
        assert not first.cached and len(first.median_us) == (15 if cols <= 32 else 12)
        samples = json.loads(first.profile_path.read_bytes())['samples_ns']
        choice = first.comparison
        selected = {}
        for mode in choice.threads:
            base = samples[mode+'-128']
            eligible = [(sorted(base)[3], '128')]
            for size in ('64', '256'):
                key = mode+'-'+size
                wins = sum(a < b for a, b in zip(samples[key], base))
                assert choice.block_wins[key] == wins
                if wins >= 6:
                    eligible.append((sorted(samples[key])[3], size))
            threads = min(eligible)[1]
            assert choice.threads[mode] == int(threads)
            selected[mode] = samples[mode+'-'+threads]
        auto = 'thread' if cols <= (16 if weights == 'FP32' else 32) else 'warp'
        other = 'warp' if auto == 'thread' else 'thread'
        assert choice.auto_schedule == auto
        for prefix, kind, counts in (('', 'dynamic', choice.schedule_wins),
                                     ('fixed-', 'fixed', choice.fixed_schedule_wins)):
            a, b = selected[prefix+other], selected[prefix+auto]
            wins = sum(x < y for x, y in zip(a, b))
            assert counts[other] == wins
            name = prefix + (other if wins >= 6 and sorted(a)[3] < sorted(b)[3] else auto)
            assert choice.candidates[kind] == f'{name}-{choice.threads[name]}'
        dynamic = samples[choice.candidates['dynamic']]
        best = 'dynamic'
        for kind in ('fixed', 'unrolled'):
            if kind not in choice.candidates:
                continue
            candidate = samples[choice.candidates[kind]]
            wins = sum(a < b for a, b in zip(candidate, dynamic))
            assert choice.specialization_wins[kind] == wins
            if wins >= 6 and sorted(candidate)[3] < sorted(samples[choice.candidates[best]])[3]:
                best = kind
        assert first.specialization == best
        assert choice.candidates[best].endswith(f'{first.schedule}-{first.threads}')
        hit = compile_projection(**args)
        assert hit.cached and hit.gpu.ctx is None and hit.ptx == first.ptx
        assert (hit.threads, hit.blocks, hit.comparison) == (first.threads, first.blocks, choice)
        native = compile_ptx(tmp/'profile.ptx', ROOT/'examples/chapel/project.chpl',
                             '--gpu-auto-loop', '--gpu-profile=' + str(hit.profile_path))
        assert native == hit.ptx
        # Exercise the selected PTX with different data from the timing set.
        one = {'FP32': 1., 'FP16': 0x3c00, 'BF16': 0x3f80}
        x = ((C.c_float if features == 'FP32' else C.c_uint16)*cols)(*([one[features]]*cols))
        w = ((C.c_float if weights == 'FP32' else C.c_uint16)*(rows*cols))(*([one[weights]]*(rows*cols)))
        assert list(hit(x, w)) == [cols]*rows
        path = tmp/'vector.json'
        save_package(path, hit)
        data = bytes(w) + bytes(x)
        with hit.resident(w) as run:
            w[0] = 0  # Host edits must not change the already uploaded matrix.
            out = run(x)
            assert list(out) == [cols]*rows
            initial = bytes(out)
            x[0] = 0
            run.upload(x)
            run.launch(3)
            assert run.read(out) is out and list(out) == [cols-1]*rows
        result = native_package(tmp, path, 0, 3, -2, data=data + bytes(x))
        assert result.stdout == initial + bytes(out)
    print('Chapel device-specific tuning, cached launches and format checks passed')


def chapel_layout_cli():
    cmd = [sys.executable, ROOT/'bench/chapel_cuda_fusion.py', '--rows', '16', '--cols', '32',
           '--weight-uses', '1', '32', '--runs', '2', '--repeats', '2']
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=90)
    assert not result.returncode, result.stderr[-500:]
    rows = list(csv.DictReader(result.stdout.splitlines()))
    assert [(r['run'], r['activation'], r['weight_uses']) for r in rows] == [
        (run, kind, n) for run in ('1', '2') for kind in ('RELU', 'SILU') for n in ('1', '32')]
    for first, second in zip(rows[::2], rows[1::2]):
        samples = {}
        for name in ('row_major_fused', 'row_major_separate', 'packed_fused', 'packed_separate', 'pack'):
            keys = [f'{name}_ns{i}' for i in range(7)]
            assert all(first[k] == second[k] for k in keys)
            samples[name] = [int(first[k]) for k in keys]
        for row in (first, second):
            n = int(row['weight_uses'])
            a = samples['row_major_'+row['row_major_schedule']]
            b = samples['packed_'+row['packed_schedule']]
            wins = sum(n*r > fee+n*p for r, p, fee in zip(a, b, samples['pack']))
            assert int(row['packed_wins']) == wins
            assert (row['layout'] == 'packed') == (0 < int(row['min_packed_uses'] or 0) <= n)
            assert row['schedule'] == row[row['layout']+'_schedule']


def chapel_fusion_tuning(tmp, gpu):
    if not gpu or gpu.sm < 80:
        return
    chapel_layout_cli()
    rows, batch = 67, 11
    for cols, layout, fmt, kind, add_bias, add_skip in [
            (32, 'row_major', 'BF16', 'RELU', True, True),
            (32, 'packed', 'BF16', 'RELU', True, True),
            (16, 'row_major', 'FP16', 'SILU', True, False),
            (17, 'packed', 'FP16', 'SILU', False, True),
            (32, 'auto', 'BF16', 'RELU', True, True),
            (17, 'auto', 'FP16', 'SILU', False, True)]:
        args = dict(rows=rows, cols=cols, batch=batch, weights=fmt, activation=kind,
                    packed=layout == 'packed', weight_uses=1 if layout == 'auto' else None,
                    use_bias=add_bias, use_residual=add_skip, cache_dir=tmp/'tuning', repeats=2)
        first = compile_residual(**args)
        assert not first.cached and set(first.median_us) == {'fused', 'separate'}
        samples = json.loads(first.profile_path.read_bytes())['samples_ns']
        prefix = first.layout+'-' if layout == 'auto' else ''
        fused, split = samples[prefix+'fused'], samples[prefix+'separate']
        wins = sum(s < f for s, f in zip(split, fused))
        assert first.separate_wins == wins
        assert (first.schedule == 'separate') == (wins >= 6 and sorted(split)[3] < sorted(fused)[3])
        plan = compile_residual(**args)
        assert plan.cached and plan.gpu.ctx is None and plan.steps == first.steps
        assert plan.median_us == first.median_us
        if layout == 'auto':
            args['weight_uses'] = first.comparison.min_packed_uses or 1000
            plan = compile_residual(**args)
            assert plan.cached and plan.gpu.ctx is None and plan.profile_path == first.profile_path
            assert plan.packed == (first.comparison.min_packed_uses is not None)
            cost, n = plan.comparison, args['weight_uses']
            row = samples['row_major-'+cost.schedules['row_major']]
            packed = samples['packed-'+cost.schedules['packed']]
            wins = sum(n*r > fee+n*p for r, p, fee in zip(row, packed, samples['pack']))
            assert cost.packed_wins == wins
            assert plan.packed == (wins >= 6 and 0 < (cost.median_min_packed_uses or 0) <= n)
        else:
            assert plan.comparison is None and plan.layout == layout
        # A different one-hot weight in each row checks the selected layout and tails.
        w = (C.c_uint16*(rows*cols))()
        for r in range(rows):
            w[r*cols+r%cols] = 0x3f80 if fmt == 'BF16' else 0x3c00
        x = (C.c_float*(batch*cols))(*((i%5-2)/4 for i in range(batch*cols)))
        bias = (C.c_float*rows)(*((i%5-2)/8 for i in range(rows)))
        skip = (C.c_float*(rows*batch))(*((i%7-3)/16 for i in range(rows*batch)))
        prepared = plan.prepare_weights(w)
        y = plan(x, prepared, bias if add_bias else None, skip if add_skip else None)
        for i, value in enumerate(y):
            t, r = divmod(i, rows)
            z = x[t*cols+r%cols] + (bias[r] if add_bias else 0) + (skip[i] if add_skip else 0)
            ref = max(0., z) if kind == 'RELU' else z/(1+math.exp(-z))
            assert math.isclose(value, ref, rel_tol=2e-6, abs_tol=1e-7), (args, i, value, ref)
        other = (C.c_float*len(x))(*(-v for v in x))
        residual = (C.c_float*len(skip))(*(v+1 for v in skip)) if add_skip else None
        expected = plan(other, prepared, bias if add_bias else None, residual)
        with plan.resident(w, bias if add_bias else None) as run:
            out = run(x, skip if add_skip else None)
            assert bytes(out) == bytes(y)
            run.upload(other, residual)
            run.launch(2)
            assert run.read(out) is out and bytes(out) == bytes(expected)
        path = tmp/'matrix.json'
        save_package(path, plan)
        data = bytes(w) + (bytes(bias) if add_bias else b'')
        data += bytes(x) + (bytes(skip) if add_skip else b'')
        data += bytes(other) + (bytes(residual) if add_skip else b'')
        result = native_package(tmp, path, 0, 2, -2, data=data)
        assert result.stdout == bytes(y) + bytes(expected)
        if gpu.supports_graphs and layout == 'packed' and add_skip:
            result = native_package(tmp, path, 0, 2, -2, '--calibrate', data=data)
            assert result.stdout == bytes(y) + bytes(expected) and b'direct' in result.stderr
    print('Chapel fused and separate activation tuning, cached launches and weight layouts passed')


def native_chain(tmp, package, comparison, layers, cases):
    a, b, _ = layers
    params = bytes(a.weights) + bytes(a.bias) + bytes(b.weights) + bytes(a.weights) + bytes(a.bias)
    inputs = b''.join(bytes(x) for x, _ in cases)
    data = params + inputs
    metadata = native_package(tmp, package).stdout.decode().splitlines()
    assert metadata[0] == f'3 3 {comparison.min_graph_uses or 0}'
    result = native_package(tmp, package, 0, 3, -2, -1, 0, data=data)
    assert result.stdout == b''.join(y for _, y in cases)
    native_package(tmp, package, 0, 3, -2, -2, 0, data=data, failure=b'graph connections')
    native_package(tmp, package, 0, 2, -2, -1, 0, data=data, failure=b'pass count')

    # Reject another driver version and mismatched graph steps even with a valid checksum.
    payload = json.loads(package.read_bytes())['package']
    invalid = tmp/'invalid.json'
    for entry in [*payload['plans'], payload['graph']]:
        entry['key']['gpu']['driver'] += 1
    invalid.write_text(json.dumps(dict(package=payload, checksum=project_cuda._digest(payload))))
    native_package(tmp, invalid, 0, 3, -2, -1, 0, data=data, failure=b'GPU or CUDA driver')
    payload['graph']['key']['steps'][0][0] += 1
    invalid.write_text(json.dumps(dict(package=payload, checksum=project_cuda._digest(payload))))
    native_package(tmp, invalid, failure=b'graph profile')

    # Force both launch modes and a separate activation regardless of local
    # timing noise. The fourth layer must reuse the second output buffer.
    times = dict(direct=[10]*7, graph=[7]*7, first=[9]*7, capture=[7]*7)
    with patch('project_cuda.measure_fusion', return_value=dict(fused=[2]*7, separate=[1]*7)), \
            patch('project_cuda._measure_graph', return_value=times):
        split = compile_residual(16, 32, a.plan.batch, activation='SILU', weights='FP16',
                                 use_bias=False, cache_dir=tmp/'split', repeats=2)
        path = tmp/'four.json'
        with resident_chain(*layers, replace(b, plan=split), graph=AutoGraph(4, retune=True)) as run:
            expected = b''.join(bytes(run(x)) for x, _ in cases)
            save_package(path, *(layer.plan for layer in layers), split, graph=run.comparison)
    for uses, mode in [(3, b'direct'), (4, b'graph')]:
        result = native_package(tmp, path, uses, 1, -2, -1, 0, -1, data=params + bytes(b.weights) + inputs)
        assert result.stdout == expected and mode in result.stderr, result.stderr
    result = native_package(tmp, path, 1000, 1, -2, -1, 0, -1, '--calibrate',
                            data=params + bytes(b.weights) + inputs)
    assert result.stdout == expected and b'threshold=' in result.stderr
    print('Native Chapel chains matched Python with direct launches and CUDA Graph replay')


def chapel_chain(tmp, gpu):
    if not gpu or gpu.sm < 80:
        return
    batch = 11
    opts = dict(batch=batch, cache_dir=tmp/'chain', repeats=2)
    up = compile_residual(32, 16, activation='RELU', packed=True, use_residual=False, **opts)
    down = compile_residual(16, 32, activation='SILU', weights='FP16', use_bias=False, **opts)
    final = compile_residual(32, 16, activation='RELU', packed=True, **opts)
    w1, w2 = (C.c_uint16*512)(), (C.c_uint16*512)()
    for i in range(32):
        w1[i*16+i%16] = 0x3f80
        w2[(i%16)*32+i] = 0x3800
    bias = (C.c_float*32)(*((i%5-2)/4 for i in range(32)))
    prepared = up.prepare_weights(w1)
    # Keep layer zero live both through the next matrix and as a later residual.
    layers = (Layer(up, w1, bias), Layer(down, w2, skip_from='input'),
              Layer(final, prepared, bias, skip_from=0, prepared=True))
    cases = []
    for sign in (-1, 1):
        x = (C.c_float*(batch*16))(*(sign*(i%9-4)/8 for i in range(batch*16)))
        hidden = up(x, prepared, bias)
        reduced = down(hidden, w2, skip=x)
        expected = final(reduced, prepared, bias, hidden)
        cases.append((x, bytes(expected)))
    assert cases[0][1] != cases[1][1]
    with resident_chain(*layers) as run:
        out = (C.c_float*(batch*32))()
        for x, expected in cases:
            run.upload(x)
            run.launch(3)
            assert run.read(out) is out and bytes(out) == expected
    for graph in (False, True) if gpu.supports_graphs else (False,):
        # The fourth layer can overwrite the second output, but never the original input.
        with resident_chain(*layers, layers[1], graph=graph) as run:
            for x, expected in cases:
                hidden = (C.c_float*(batch*32)).from_buffer_copy(expected)
                run.upload(x)
                run.launch(3)
                assert bytes(run.read()) == bytes(down(hidden, w2, skip=x))
        # External residuals are passed in layer order.
        with resident_chain(layers[0], Layer(down, w2), Layer(final, w1, bias), graph=graph) as run:
            for x, expected in cases:
                assert bytes(run(x, x, up(x, prepared, bias))) == expected
    if gpu.supports_graphs:
        profile = tmp/'chain.json'
        for uses, cached in ((1, False), (100, True)):
            policy = AutoGraph(uses, profile_out=profile if cached else None)
            with resident_chain(*layers, graph=policy) as run:
                for x, expected in cases:
                    run.upload(x)
                    run.launch(3)
                    assert bytes(run.read()) == expected
                    cost = run.comparison
                    assert cost.cached == cached and cost.count == 3
                    assert run.graph == (cost.min_graph_uses is not None and uses >= cost.min_graph_uses)
                if cached:
                    assert cost.profile_path == profile
                else:
                    assert cost.profile_path.parent == tmp/'chain'/'graphs'
        with patch('project_cuda._measure_graph', side_effect=AssertionError('unexpected probe')):
            with resident_chain(*layers, graph=AutoGraph(10, profile_in=profile)) as run:
                assert run.comparison.count == 3 and run.comparison.cached
                for x, expected in cases:
                    run.upload(x)
                    run.launch(3)
                    assert bytes(run.read()) == expected
        deploy = tmp/'deployment'
        deploy.mkdir()
        package = deploy/'chain.json'
        save_package(package, up, down, final, graph=run.comparison)
        original = package.read_bytes()
        native_chain(tmp, package, run.comparison, layers, cases)
        with TestCase().assertRaisesRegex(ValueError, 'graph|ptx'):
            save_package(package, up, final, down, graph=run.comparison)
        assert package.read_bytes() == original
        for src in (ROOT/'examples/chapel/project_cuda.py', ROOT/'runtime/python/cfabric_cuda.py'):
            shutil.copyfile(src, deploy/src.name)
        # Only the two Python files and the deployment JSON are on the import path.
        script = """
import ctypes as C
import sys
import project_cuda as cuda

def unexpected(*args, **kwargs):
    raise AssertionError('unexpected compiler, cache access or probe')

cuda.subprocess.Popen = cuda._cache_root = cuda._measure_graph = unexpected
bundle = cuda.load_package('chain.json')
up, down, final = bundle.plans
assert bundle.graph_count == 3
def read(dtype):
    return dtype.from_buffer_copy(sys.stdin.buffer.read(C.sizeof(dtype)))

w1, w2 = read(C.c_uint16*512), read(C.c_uint16*512)
bias = read(C.c_float*32)
layers = (cuda.Layer(up, w1, bias), cuda.Layer(down, w2, skip_from='input'),
          cuda.Layer(final, w1, bias, skip_from=0))
with cuda.resident_chain(*layers, graph=bundle.graph(100)) as run:
    for _ in range(2):
        run.upload(read(C.c_float*(up.batch*up.cols)))
        run.launch(bundle.graph_count)
        sys.stdout.buffer.write(bytes(run.read()))
"""
        inputs = bytes(w1) + bytes(w2) + bytes(bias) + b''.join(bytes(x) for x, _ in cases)
        result = subprocess.run([sys.executable, '-B', '-S', '-c', script], cwd=deploy,
                                env=dict(os.environ, PATH='', PYTHONPATH=''), input=inputs,
                                capture_output=True, timeout=90)
        assert result.returncode == 0, result.stderr[-700:]
        assert result.stdout == b''.join(expected for _, expected in cases)
        print('Packaged Chapel CUDA chain ran without compiler, sources or tuning cache')
        print('Chapel imported CUDA Graph profile matched the original chain')
        print('Chapel automatic CUDA Graph selection and cached launch costs passed')
        print('Chapel CUDA Graph replay matched separate calls with changing inputs and residuals')
    print('Chapel resident chains, input and intermediate residuals, and repeated launches passed')


def chapel_profile_cli(tmp, gpu):
    if not gpu or gpu.sm < 80 or not gpu.supports_graphs:
        return
    directory = tmp/'offline-profiles'
    cmd = [sys.executable, ROOT/'bench/chapel_cuda_resident.py', '--cols', '32',
           '--rows', '48', '64', '--batch', '3', '--packed', '--weights', 'FP16',
           '--graph-uses', '1', '50', '--repeats', '2']

    def invoke(*args):
        result = subprocess.run([*cmd, *args], capture_output=True, text=True, timeout=90)
        assert not result.returncode, result.stderr[-500:]
        return list(csv.DictReader(result.stdout.splitlines()))

    def check_choice(row, samples):
        # Compare total integer costs directly, independent of the threshold formula.
        n = int(row['uses'])
        wins = sum(d*n > c + max(f, g) + (n-1)*g for d, g, c, f in
                   zip(samples['direct'], samples['graph'], samples['capture'], samples['first']))
        assert int(row['graph_wins']) == wins
        median = int(row['median_min_graph_uses'] or 0)
        assert (row['mode'] == 'graph') == (0 < median <= n and wins >= 6)
        assert (row['mode'] == 'graph') == (0 < int(row['min_graph_uses'] or 0) <= n)

    recorded = invoke('--profiles-out', directory)
    assert len(recorded) == 4 and [r['cached'] for r in recorded] == ['False', 'True']*2
    for r in recorded:
        check_choice(r, json.loads((directory/r['rows']/'chain.json').read_bytes())['samples_ns'])
    files = {path: path.read_bytes() for path in directory.rglob('*.json')}
    assert len(files) == 6
    # Each invocation uses a fresh process and an empty cache.
    packages = tmp/'packages'
    loaded = invoke('--profiles-in', directory, '--packages-out', packages)
    assert loaded == [dict(r, cached='True') for r in recorded]
    assert all(path.read_bytes() == content for path, content in files.items())
    assert sorted(p.name for p in packages.iterdir()) == ['48.json', '64.json']
    assert invoke('--packages-in', packages) == loaded
    calibrated = tmp/'calibrated'
    before = {p.name: p.read_bytes() for p in packages.iterdir()}
    costs = invoke('--native', '--packages-in', packages, '--packages-out', calibrated)
    assert before == {p.name: p.read_bytes() for p in packages.iterdir()}
    assert invoke('--packages-in', calibrated) == loaded
    assert [r['runtime'] for r in costs] == ['python', 'python', 'c', 'c']*2
    for r in costs:
        path = calibrated/(r['rows'] + '.json')
        saved = json.loads(path.read_bytes())['package']
        if r['runtime'] == 'python':
            check_choice(r, saved['graph']['samples_ns'])
            continue
        samples = saved['graph'].pop('native_samples_ns')
        assert saved == json.loads(before[path.name])['package']
        assert project_cuda._valid_samples(samples, project_cuda.GRAPH_SAMPLES)
        threshold = int(r['min_graph_uses'] or 0)
        assert native_package(tmp, path).stdout.splitlines()[0] == f'2 2 {threshold}'.encode()
        check_choice(r, samples)
    bad = subprocess.run([*cmd, '--native', '--packages-in', packages, '--packages-out', packages],
                         capture_output=True, text=True, timeout=90)
    assert bad.returncode and 'distinct directories' in bad.stderr
    print('Native CUDA calibration preserved Python profiles and exported C thresholds')
    bad = subprocess.run([*cmd, '--profiles-in', directory, '--repeats', '3'],
                         capture_output=True, text=True, timeout=90)
    assert bad.returncode and 'requires count=2' in bad.stderr
    print('Chapel graph profile export and fresh-process import passed')


def chapel_stages(tmp, gpu):
    src = ROOT/'examples/chapel/project_stages.chpl'
    pack = compile_ptx(tmp/'pack.ptx', ROOT/'examples/gpu/pack_mma.c')
    for mode in ([], ['--gpu-tensor-cores'], ['--gpu-tensor-cores=packed']):
        ptx = compile_ptx(tmp/'stages.ptx', src, '--gpu-auto-loop', '-sactivation=SILU', *mode)
        assert ptx.count('.entry ') == 1 and 'ex2.approx.f32' in ptx
        assert ('mma.sync' in ptx) == bool(mode)
        if not gpu or (mode and gpu.sm < 80):
            continue
        rows, k, batch = 19, 32, 9
        x = (C.c_float*(batch*k))(*(i%7-3 for i in range(batch*k)))
        w = (C.c_uint16*(rows*k))(*(0x3f80 if i%3 else 0xbf80 for i in range(rows*k)))
        scale = (C.c_float*batch)(*(1/(t+1) for t in range(batch)))
        skip = (C.c_float*(rows*batch))(*(i%5 for i in range(rows*batch)))
        y = (C.c_float*(rows*batch+2))(*([-999]*(rows*batch+2)))
        weights = w
        if mode and mode[0].endswith('packed'):
            weights = (C.c_uint16*(32*k))()
            gpu.run(pack, [w, weights], [(0, 0), (1, 0), rows, k], 2, 128)
        gpu.run(ptx, [x, weights, scale, skip, y],
                [(0, 0), (1, 0), (2, 0), (3, 0), (4, 4), rows, k, batch], 1, 32)
        assert y[0] == y[-1] == -999
        for i in range(rows*batch):
            t, r = divmod(i, rows)
            z = scale[t]*sum(x[t*k+j]*(1 if w[r*k+j] == 0x3f80 else -1) for j in range(k))
            want = z/(1+math.exp(-z))+skip[i]
            assert math.isclose(y[i+1], want, rel_tol=2e-6, abs_tol=1e-6), (mode, i, y[i+1], want)


def chapel_matrix(tmp, gpu):
    pack = compile_ptx(tmp/'pack.ptx', ROOT/'examples/gpu/pack_mma.c')
    for fmt in ('bf16', 'f16'):
        for activation in (None, 'NONE', 'RELU', 'SILU'):
            stem = 'project_residual' if activation else 'project_batch'
            source = ROOT/f'examples/chapel/{stem}.chpl'
            weight = 'FP16' if fmt == 'f16' else 'BF16'
            flags = ['--gpu-auto-loop', '-sweightFormat=' + weight]
            if activation in ('RELU', 'SILU'):
                flags.append('-sactivation=' + activation)
            scalar = compile_ptx(tmp/'scalar.ptx', source, *flags)
            assert 'mma.sync' not in scalar
            ptx = compile_ptx(tmp/'tensor.ptx', source, '--gpu-tensor-cores', *flags)
            tiled = compile_ptx(tmp/'packed.ptx', source, '--gpu-tensor-cores=packed', *flags)
            pipeline = compile_ptx(tmp/'async.ptx', source, '--gpu-tensor-cores=packed',
                                   '--gpu-async-tiles', *flags)
            assert 'cf_scratch[8192]' in pipeline and 'cp.async' not in tiled
            assert pipeline.count('cp.async.ca.shared.global') == 8
            assert 'cp.async.wait_group 1;' in pipeline and 'cp.async.wait_group 0;' in pipeline
            assert 'mma.sync' in tiled and 'ld.global.b64' in tiled
            assert f'mma.sync.aligned.m16n8k16.row.col.f32.{fmt}.{fmt}.f32' in ptx
            assert '.local' not in ptx
            for kernel in (scalar, ptx, tiled, pipeline):
                assert kernel.count('.entry ') == 1
                assert ('ex2.approx.f32' in kernel) == (activation == 'SILU')
            if not gpu or gpu.sm < 80:
                continue
            # Odd output and batch tails, K tail, shifted weight pointer,
            # undersubscribed grid, non-warp block and an empty reduction.
            for rows, k, batch, shift, threads in [
                    (16, 16, 8, 0, 32), (1, 16, 1, 0, 64), (139, 64, 13, 0, 32),
                    (31, 33, 5, 0, 32), (19, 32, 3, 1, 64), (32, 16, 6, 0, 33),
                    (17, 0, 2, 0, 64), (65, 2048, 7, 0, 128)]:
                x = (C.c_float*(batch*k+1))()
                w = (C.c_uint16*(rows*k+1))()
                y = (C.c_float*(rows*batch+2))()
                bias = (C.c_float*rows)(*(j % 7 for j in range(rows)))
                skip = (C.c_float*(rows*batch))(*(j % 5 for j in range(rows*batch)))
                y[0] = y[-1] = -9999
                for j in range(batch*k):
                    x[j] = (j*7 % 17)-8
                for i in range(rows*k):
                    value = float((i*3 % 13)-6)
                    w[shift+i] = (struct.unpack('<I', struct.pack('<f', value))[0] >> 16
                                  if fmt == 'bf16' else struct.unpack('<H', struct.pack('<e', value))[0])
                slots = [(0, 0), (1, 2*shift)]
                if activation:
                    slots.extend([(3, 0), (4, 0)])
                slots.extend([(2, 4), rows, k, batch])
                gpu.run(ptx, [x, w, y, bias, skip], slots, 1, threads)
                assert y[0] == y[-1] == -9999
                expected = bytes(y)
                if k == 64:
                    C.memset(y, 0, C.sizeof(y))
                    y[0] = y[-1] = -9999
                    gpu.run(scalar, [x, w, y, bias, skip], slots, 1, threads)
                    assert expected == bytes(y), (stem, fmt, activation, 'scalar')
                length = ((rows+15)//16)*((k+15)//16)*256
                packed = (C.c_uint16*(length+2))()
                packed[0] = packed[-1] = 12345
                gpu.run(pack, [w, packed], [(0, 2*shift), (1, 2), rows, k],
                        length//1024+1, 128)
                assert packed[0] == packed[-1] == 12345
                C.memset(y, 0, C.sizeof(y))
                y[0] = y[-1] = -9999
                # Offset by 2 bytes only on the fallback alignment case.
                if not shift:
                    packed = (C.c_uint16*(length+1))(*packed[1:])
                gpu.run(tiled, [x, packed, y, bias, skip], slots, 1, threads)
                assert expected == bytes(y), (stem, fmt, rows, k, batch, 'packed')
                C.memset(y, 0, C.sizeof(y))
                y[0] = y[-1] = -9999
                gpu.run(pipeline, [x, packed, y, bias, skip], slots, 1, threads)
                assert expected == bytes(y), (stem, fmt, rows, k, batch, 'async')
                for i in range(rows*batch):
                    t, r = divmod(i, rows)
                    ref = sum(x[t*k+j]*(((r*k+j)*3 % 13)-6) for j in range(k))
                    if activation:
                        ref += bias[r]+skip[i]
                    if activation == 'RELU':
                        ref = max(0., ref)
                    if activation == 'SILU':
                        ref = ref / (1 + math.exp(-ref)) if ref > -90 else 0.
                        ok = math.isclose(y[i+1], ref, rel_tol=2e-6, abs_tol=1e-7)
                    else:
                        ok = y[i+1] == ref
                    assert ok, (stem, fmt, activation, rows, k, batch, i, y[i+1], ref)
                if k == 2048:
                    # Inexact inputs distinguish MMA rounding from an FP32 fallback.
                    for j in range(batch*k):
                        x[j] /= 7
                    gpu.run(ptx, [x, w, y, bias, skip], slots, 1, threads)
                    expected = bytes(y)
                    shifted = (C.c_float*len(x))(0, *x[:-1])
                    for buf, offset in ((x, 0), (shifted, 4)):
                        C.memset(y, 0, C.sizeof(y))
                        y[0] = y[-1] = -9999
                        gpu.run(tiled, [buf, packed, y, bias, skip],
                                [(0, offset), *slots[1:]], 1, threads)
                        assert bytes(y) == expected, (stem, fmt, offset)
    if gpu and gpu.sm >= 80:
        print('Chapel BF16 and FP16 projections, bias, residual, ReLU, SiLU and tails passed')


def routing(tmp, gpu):
    ptx = compile_ptx(tmp/'route.ptx', ROOT/'examples/gpu/route_top8.c')
    assert '.target sm_80' in ptx and '.local' not in ptx
    for op in ('shfl.sync.idx', 'redux.sync.min.u32', 'vote.sync.ballot'):
        assert op in ptx
    if not gpu or gpu.sm < 80:
        return
    widths = set()
    for count in (8, 31, 32, 33, 155, 256):
        cases = [[0.]*count, [-3.4e38]*count,
                 [0. if i < 6 else -10. for i in range(count)],
                 [float(i)-count for i in range(count)],
                 [float((i*97+21) % 29) for i in range(count)]]
        for x in (math.nan, math.inf, -math.inf):
            cases.append([0.]*(count-1)+[x])
        rows = len(cases)
        scores = (C.c_float*(rows*count))(*(v for case in cases for v in case))
        for pct in (0, 50, 82, 100):
            ids = (C.c_uint*(rows*8))(*([999]*(rows*8)))
            weights = (C.c_float*(rows*8))()
            keep = (C.c_uint*(rows+1))(*([999]*(rows+1)))
            gpu.run(ptx, [scores, ids, weights, keep],
                    [(0, 0), (1, 0), (2, 0), (3, 0), rows, count, pct], 3, 128)
            assert keep[rows] == 999
            for r, case in enumerate(cases):
                n = 0
                if all(map(math.isfinite, case)):
                    order = sorted(range(count), key=lambda i: -case[i])[:8]
                    mass = [math.exp(case[i]-case[order[0]]) for i in order]
                    n = 8
                    if pct:
                        for k in (4, 6):
                            if sum(mass[:k])*100 >= sum(mass)*pct:
                                n = k
                                break
                    widths.add(n)
                    assert ids[r*8:r*8+n] == order[:n], (r, count, pct, ids[r*8:r*8+n], order)
                    for i in range(n):
                        assert abs(weights[r*8+i]-mass[i]/sum(mass[:n])) < 2e-6
                assert keep[r] == n, (r, count, pct, keep[r], n)
                assert ids[r*8+n:r*8+8] == [999]*(8-n)
    assert widths == {4, 6, 8}
    print('Warp routing, stable ties, mass thresholds and invalid scores passed')


def candidate_projection(tmp, gpu):
    pack = compile_ptx(tmp/'gather.ptx', ROOT/'examples/gpu/pack_mma.c', '-DPACK_CANDIDATES')
    proj = compile_ptx(tmp/'draft.ptx', ROOT/'examples/chapel/project_batch.chpl',
                       '--gpu-auto-loop', '--gpu-tensor-cores=packed')
    if not gpu or gpu.sm < 80:
        return
    rows, k, source_rows = 19, 64, 144
    ids = (C.c_uint*rows)(*((i*41+77) % source_rows for i in range(rows)))
    ids[3], ids[4] = ids[7], source_rows
    w = (C.c_uint16*(k*source_rows))()
    for i in range(len(w)):
        w[i] = struct.unpack('<I', struct.pack('<f', float((i*3 % 127)-63)))[0] >> 16
    packed = (C.c_uint16*(32*k+1))()
    C.memset(packed, 0xff, C.sizeof(packed))
    gpu.run(pack, [w, packed, ids],
            [(0, 0), (1, 0), rows, k, (2, 0), source_rows], 3, 128)
    assert packed[-1] == 65535
    for i in range(32*k):
        r = (i//(k*16))*16+i//8 % 16
        j = i//256 % (k//16)*16+i//128 % 2*8+i % 8
        ref = w[ids[r]*k+j] if r < rows and ids[r] < source_rows else 0
        assert packed[i] == ref, (r, j, packed[i], ref)
    x = (C.c_float*(7*k))(*(i % 5-2 for i in range(7*k)))
    y = (C.c_float*(7*rows))()
    gpu.run(proj, [x, packed, y], [(0, 0), (1, 0), (2, 0), rows, k, 7], 1, 128)
    for t in range(7):
        for r, token in enumerate(ids):
            ref = sum(x[t*k+j]*(((token*k+j)*3 % 127)-63) for j in range(k))
            assert y[t*rows+r] == (ref if token < source_rows else 0)
    print('Packed draft candidate gather and projected token ordering passed')


def verification(tmp, gpu):
    ptx = compile_ptx(tmp/'width.ptx', ROOT/'examples/gpu/verify_width.c')
    assert 'shfl.sync.idx' in ptx and '.local' not in ptx
    if not gpu or gpu.sm < 70:
        return
    rows = 12
    slots = (C.c_int*rows)(*((5*i+2) % rows for i in range(rows)))
    temps = (C.c_float*rows)(*(0. if i % 2 else .75 for i in range(rows)))
    scores = (C.c_float*(rows*112))()
    tokens = (C.c_int*(rows*7))()
    ids = (C.c_int*(rows*112))()
    widths = (C.c_int*(rows+1))()
    for r, slot in enumerate(slots):
        for step in range(7):
            high = (step+r) % 16
            tokens[7*r+step] = 100*slot+high if r < 8 else 100*slot+r-8
            for j in range(16):
                scores[r*112+step*16+j] = 0 if j == high else (-20 if step < r else 0)
                ids[slot*112+step*16+j] = 100*slot + (j if r != 11 else 7)
    for cached in (0, 1):
        for cost in (0., 4., 25.):
            C.memset(widths, 0xff, C.sizeof(widths))
            args = [(0, 0), (1, 0) if cached else 0, (2, 0) if cached else 0,
                    (3, 0), (4, 0), (5, 0), rows, cached]
            args += [struct.unpack('<I', struct.pack('<f', v))[0] for v in (.6, .35, cost)]
            gpu.run(ptx, [scores, ids, tokens, slots, temps, widths], args, 4, 128)
            assert widths[rows] == -1
            for r, slot in enumerate(slots):
                width, survival, expected, best = 1, 1., 1., .01
                for step in range(7):
                    off = step*16
                    logits = scores[r*112+off:r*112+off+16]
                    mass = [math.exp((s-max(logits))/(temps[slot] or 1.)) for s in logits]
                    match = [v for j, v in enumerate(mass)
                             if cached and ids[slot*112+off+j] == tokens[7*r+step]]
                    survival *= (sum(match) if match else 1.) / sum(mass)
                    expected += survival
                    rate = expected/(100+cost*(step+1))
                    if (rate > best if cost else survival >= (.35 if temps[slot] else .6)):
                        width, best = step+2, rate
                assert widths[slot] == width, (cached, cost, r, widths[slot], width)
    print('Cost and survival-based verification, cached IDs and slot remapping passed')


def test_cuda_tiles():
    session_lifetime()
    graph_lifetime()
    resident_transfers()
    chain_transfers()
    try:
        cu = C.CDLL('libcuda.so.1')
    except OSError:
        cu = None
    gpu = Device(cu) if cu and cu.cuInit(0) == 0 else None
    before, after = C.c_void_p(), C.c_void_p()
    if gpu:
        check(cu.cuCtxGetCurrent(C.byref(before)))
        assert len(gpu.identity()['uuid']) == 32
    with tempfile.TemporaryDirectory() as d:
        chapel_native_reader(Path(d))
        native_specialized_vectors(Path(d), gpu)
        graph_selection(Path(d))
        graph_profiles(Path(d))
        launch_sequence(Path(d), gpu)
        candidate_projection(Path(d), gpu)
        verification(Path(d), gpu)
        routing(Path(d), gpu)
        e4m3(Path(d), gpu)
        blackwell(Path(d), gpu)
        nvfp4_matrix(Path(d), gpu)
        chapel_formats(Path(d), gpu)
        chapel_schedule(Path(d), gpu)
        chapel_shared_grid(Path(d), gpu)
        chapel_resident(gpu)
        chapel_rectangular_grid(Path(d), gpu)
        native_compiler_tuning(Path(d), gpu)
        chapel_tuning(Path(d), gpu)
        chapel_fusion_tuning(Path(d), gpu)
        chapel_chain(Path(d), gpu)
        chapel_profile_cli(Path(d), gpu)
        chapel_stages(Path(d), gpu)
        chapel_matrix(Path(d), gpu)
    if gpu:
        check(cu.cuCtxGetCurrent(C.byref(after)))
        assert before.value == after.value
    else:
        print('CUDA tile compilation passed, no CUDA device')


if __name__ == '__main__':
    test_cuda_tiles()
