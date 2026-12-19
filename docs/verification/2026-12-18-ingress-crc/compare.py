"""Build the append probe from two CMake Release trees, or check recorded runs."""
import csv
from pathlib import Path
import shlex
import shutil
from statistics import median
import subprocess
import sys

HERE = Path(__file__).resolve().parent
TARGET = 'gtrader_ingress_classified_prefix_cut_v1_test'
SEEDS = {521: 1368964394, 6000: 3705842666}


def build(tree, label, work):
    # Use the executable's include paths and libraries with Unix Makefiles.
    cache = (tree / 'CMakeCache.txt').read_text().splitlines()
    assert 'CMAKE_BUILD_TYPE:STRING=Release' in cache
    source = Path(next(line.split('=', 1)[1] for line in cache
                       if line.startswith('CMAKE_HOME_DIRECTORY:INTERNAL=')))
    config = tree / 'CMakeFiles' / (TARGET + '.dir')
    link = shlex.split((config / 'link.txt').read_text())
    libs = link[link.index(TARGET) + 1:]
    includes = next(line.split('=', 1)[1] for line in (config / 'flags.make').read_text().splitlines()
                    if line.startswith('CXX_INCLUDES ='))
    assert libs
    compiler = [link[0], '-O3', '-std=c++20', *shlex.split(includes), HERE / 'append_probe.cpp']
    subprocess.run([*compiler, *libs, '-o', work / (label + '-time')], check=True, cwd=tree)
    replay = (source / 'runtime/src/journal_replay_v1.cpp').read_text()
    start = 'void JournalCrc32V1::update(std::span<const std::uint8_t> bytes) noexcept {'
    assert replay.count(start) == 1
    counter = work / (label + '-count.cpp')
    counter.write_text('#include <cstdint>\nextern std::uint64_t crc_bytes;\n' +
                       replay.replace(start, start + '\n  ::crc_bytes+=bytes.size();'))
    subprocess.run([*compiler, '-DCOUNT_CRC', counter, *libs, '-o', work / (label + '-count')],
                   check=True, cwd=tree)


def compare(before, after, work):
    work.mkdir()
    for tree, label in ((before, 'before'), (after, 'after')):
        build(tree, label, work)
    for n, crc in SEEDS.items():
        seed = work / f'seed-{n}'
        subprocess.run([work / 'before-time', seed, '0', str(n)], check=True)
        for label in ('before', 'after'):
            path = work / f'{label}-{n}'
            shutil.copyfile(seed, path)
            result = subprocess.run([work / (label + '-count'), path, str(n), '64'],
                                    stdout=subprocess.PIPE, text=True)
            # The before binary must fail the bound on work for 64 new records.
            assert result.returncode == int(label == 'before')
            size, count, _, hashed, checksum = map(int, result.stdout.strip().split(','))
            extra = (64*n + sum(range(64))) * 160 if label == 'before' else 0
            assert (size, count, hashed, checksum) == (n, 64, 64*(152+160)+extra, crc)
            print(label, n, hashed, checksum)
        expected = (work / f'before-{n}').read_bytes()
        assert expected == (work / f'after-{n}').read_bytes()
        for i in range(1, 7):
            for label in (('before', 'after') if i % 2 else ('after', 'before')):
                path = work / f'run-{n}-{i}-{label}'
                shutil.copyfile(seed, path)
                row = subprocess.check_output([work / (label + '-time'), path, str(n), '64'], text=True)
                assert path.read_bytes() == expected
                yield f'{i},{label},' + row


def check(path):
    with path.open() as stream:
        rows = list(csv.reader(stream))
    assert len(rows) == 24
    for n, crc in SEEDS.items():
        times = {'before': [], 'after': []}
        for i in range(1, 7):
            for label in (('before', 'after') if i % 2 else ('after', 'before')):
                run, name, size, count, ns, hashed, checksum = rows.pop(0)
                assert (int(run), name, int(size), int(count), int(hashed), int(checksum)) == (
                    i, label, n, 64, 0, crc)
                assert int(ns) > 0
                times[name].append(int(ns) / 64000)
        print(path.name, n, *(round(median(series), 3) for series in times.values()),
              sum(b > a for b, a in zip(times['before'], times['after'])))


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('Run with assertions enabled')
    if len(sys.argv) == 1:
        for system in ('mac', 'linux'):
            check(HERE / (system + '.csv'))
    elif len(sys.argv) == 4:
        old, new, dest = [Path(x).resolve() for x in sys.argv[1:]]
        result = list(compare(old, new, dest))
        (dest / 'runs.csv').write_text(''.join(result))
        check(dest / 'runs.csv')
    else:
        sys.exit('Usage: compare.py [BEFORE_BUILD AFTER_BUILD NEW_DIRECTORY]')
