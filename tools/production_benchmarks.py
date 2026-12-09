"""Generate checked production workloads and their AOT entry registry."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys

# GN can run this script from the build directory.
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools.aot_benchmarks import compile_workloads, native_image_declaration
from tools.production_cases import DECLARATIONS, container_cases
from tools.production_json_cases import DECLARATIONS as JSON_DECLARATIONS, json_cases
from tools.production_json_more_cases import json_more_cases
from tools.production_async_cases import DECLARATIONS as ASYNC_DECLARATIONS, async_cases
from tools.production_churn_cases import DECLARATIONS as CHURN_DECLARATIONS, CLEANUP, churn_cases
from tools.production_collection_cases import DECLARATIONS as COLLECTION_DECLARATIONS, collection_cases
from tools.production_array_cases import DECLARATIONS as ARRAY_DECLARATIONS, array_cases
from tools.production_string_cases import DECLARATIONS as STRING_DECLARATIONS, string_cases


def cases() -> list[dict]:
    return (container_cases() + collection_cases() + array_cases() + string_cases() + json_cases() +
            json_more_cases() + async_cases() + churn_cases())


def cpp_string(value: str) -> str:
    return 'R"json(' + value + ')json"'


def generate(compiler: Path, output: Path, workloads: list[str] | None = None) -> None:
    records = cases()
    if workloads is not None:
        selected = set(workloads)
        unknown = selected - {record['name'] for record in records}
        if unknown:
            raise ValueError('Expected registered workload names; unknown: ' + ', '.join(sorted(unknown)))
        records = [record for record in records if record['name'] in selected]
    output.mkdir(parents=True, exist_ok=True)
    definitions = [
        DECLARATIONS,
        JSON_DECLARATIONS,
        ASYNC_DECLARATIONS,
        CHURN_DECLARATIONS,
        COLLECTION_DECLARATIONS,
        ARRAY_DECLARATIONS,
        STRING_DECLARATIONS,
        "let jsonSource: string = '';",
        CLEANUP,
    ]
    exports = list(dict.fromkeys(record.get('cleanup', 'cleanupNone') for record in records))
    for index, case in enumerate(records):
        definitions.append(case.get('declarations', ''))
        prepare = f'prepare{index}'
        entry = f'entry{index}'
        case['prepare_name'] = prepare
        case['entry_name'] = entry
        exports.extend([prepare, entry])
        size = 'size' if 'size' in case['setup'] else '_size'
        seed = 'seed' if 'seed' in case['setup'] else '_seed'
        signature = f'export async func {entry}(): Future<int>' if case.get('asynchronous') else f'export func {entry}(): int'
        definitions += [f'export func {prepare}({size}: int, {seed}: int): void {{ {case["setup"]} }}',
                        signature + ' { ' + case['body'] + ' }']
    source = output / 'workload.vela'
    source.write_text('\n'.join(definitions) + '\n', encoding='utf-8', newline='\n')
    manifest = compile_workloads(compiler, source, exports, output)
    indices = {record['name']: record['function'] for record in manifest['exports']}
    header = ['#pragma once', '#include <array>',
              '#include "benchmarks/production/contract.h"',
              '#include "runtime/native/native_image.h"', native_image_declaration(manifest),
              'namespace vela::benchmarks::production {',
              'inline const auto* const kImage = ' + manifest['image'] + '();',
              'inline constexpr auto kCases = std::to_array<Case>({']
    for case in records:
        header.append('  {.name = ' + json.dumps(case['name']) + ', .kind = Kind::' + case['kind'] +
                      ', .size = ' + str(case['size']) + ', .expected = ' + str(case['expected']) +
                      ', .prepare = ' + str(indices[case['prepare_name']]) +
                      ', .function = ' + str(indices[case['entry_name']]) +
                      ', .cleanup = ' + str(indices[case.get('cleanup', 'cleanupNone')]) +
                      ', .family = Family::' + (case['family'] if 'family' in case else {'containers': 'Containers', 'json': 'Json', 'async': 'Async', 'longrun': 'Churn'}[case['name'].split('/')[0]]) +
                      ', .json = {' + ', '.join('.' + key + ' = ' +
                          (str(value) if isinstance(value, int) else cpp_string(value))
                          for key, value in case.get('json', {}).items()) + (',' if case.get('json') else '') + '},' +
                      ''.join(' .' + key + ' = ' + enum + '::' + case[key] + ',' for key, enum in (
                          ('collection_type', 'CollectionType'), ('key_shape', 'KeyShape'), ('operation', 'CollectionOperation'), ('array_operation', 'ArrayOperation')) if key in case) +
                      ' .argument = ' + ('(-9223372036854775807LL - 1)' if case.get('argument') == -(2**63) else str(case.get('argument', 0))) + ',' +
                      ('.string_operation = StringOperation::' + case['string_operation'] + ',' if 'string_operation' in case else '') +
                      '.text = ' + cpp_string(case.get('text', '')) + ',' +
                      '.completion = Completion::' + ('Future' if case.get('asynchronous') else 'Immediate') + ',' +
                      '.cleanup_completion = Completion::' + ('Future' if case.get('cleanup') == 'cleanupTasks' else 'Immediate') + ',},')
    header += ['});', '}', '']
    (output / 'entries.h').write_text('\n'.join(header), encoding='utf-8', newline='\n')
    (output / 'cases.json').write_text(json.dumps(records, ensure_ascii=False, indent=2) + '\n',
                                     encoding='utf-8', newline='\n')


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--workload', action='append', help='Compile only these registered workloads')
    arguments = parser.parse_args()
    generate(arguments.compiler.resolve(), arguments.output.resolve(), arguments.workload)


if __name__ == '__main__':
    main()
