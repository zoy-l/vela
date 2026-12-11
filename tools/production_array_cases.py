"""Array builtins, callback state, selection distributions and element layouts."""

DECLARATIONS = """
let extendedArray: int[] = [];
let extendedDoubles: double[] = [];
let extendedPairs: Pair[] = [];
"""


def checksum(values):
    return len(values) + sum((rank + 1) * value for rank, value in enumerate(values))


def array_cases():
    records = []
    for size in (64, 4096):
        source = list(range(size))
        setup = f'extendedArray = []; for (let i = 0; i < {size}; i++) {{ extendedArray.push(i); }}'
        def add(name, operation, body, output=None, expected=None, argument=0, prepare=setup):
            if output is not None:
                body += ('let total = result.length; for (let i = 0; i < result.length; i++) { '
                         'total += (i + 1) * result[i]; } return total;')
                expected = checksum(output)
            records.append(dict(name=f'containers/array_ops/{name}/{size}', kind='Array', family='Arrays',
                size=size, expected=expected, setup=prepare, body=body,
                array_operation=operation, argument=argument))
        add('map', 'Map', 'const result = extendedArray.map(value => value + 3); ', [v + 3 for v in source])
        add('map/captured', 'MapCaptured', 'let visits = 0; const result = extendedArray.map(value => { '
            f'visits++; return value + visits; }}); if (visits != {size}) {{ return 0; }} ', [v * 2 + 1 for v in source])
        add('reduce', 'Reduce', 'return extendedArray.reduce((sum, value) => sum + value, 0);', expected=sum(source))
        add('forEach', 'ForEach', 'let total = 0; extendedArray.forEach(value => { total += value; }); return total;', expected=sum(source))
        for position, target in (('first', 0), ('middle', size // 2), ('last', size - 1), ('missing', size)):
            for name, operation in (('some', 'Some'), ('every', 'Every'), ('findIndex', 'FindIndex'), ('find', 'Find'), ('includes', 'Includes')):
                expression = {'some': f'extendedArray.some(value => value == {target})',
                    'every': f'extendedArray.every(value => value != {target})',
                    'findIndex': f'extendedArray.findIndex(value => value == {target})',
                    'find': f'extendedArray.find(value => value == {target})',
                    'includes': f'extendedArray.includes({target})'}[name]
                expected_value = ('true' if target < size else 'false') if name in ('some', 'includes') else ('false' if target < size else 'true') if name == 'every' else str(target if target < size else -1) if name == 'findIndex' else str(target) if target < size else 'null'
                add(f'{name}/{position}', operation, f'return {expression} == {expected_value} ? 42 : 0;', expected=42, argument=target)
        for percent in (0, 100):
            limit = 1 if percent == 0 else size
            input_values = list(range(1, size + 1)) if percent == 0 else source
            prepare = (f'extendedArray = []; for (let i = 0; i < {size}; i++) '
                       '{ extendedArray.push(i + 1); }') if percent == 0 else setup
            add(f'filter/{percent}_percent', 'Filter',
                f'const result = extendedArray.filter(value => value < {limit}); ',
                [value for value in input_values if value < limit], argument=limit, prepare=prepare)
        add('filter/captured', 'FilterCaptured', 'let visits = 0; const result = extendedArray.filter(value => { '
            f'visits++; return value % 2 == 0; }}); if (visits != {size}) {{ return 0; }} ', source[::2])
        for name, operation in [('sort/default', 'SortDefault'), ('sort/comparator', 'SortComparator'), ('sort/descending', 'SortDescending')]:
            mixed = f'extendedArray = []; for (let i = 0; i < {size}; i++) {{ extendedArray.push((i * 197 + 17) % {size}); }}'
            call = 'result.sort();' if operation == 'SortDefault' else 'result.sort((left, right) => right - left);' if operation == 'SortDescending' else 'result.sort((left, right) => left - right);'
            ordered = sorted(source, key=str) if operation == 'SortDefault' else list(reversed(source)) if operation == 'SortDescending' else source
            add(name, operation, 'const result = extendedArray.slice(); ' + call, ordered, prepare=mixed)
        add('slice', 'Slice', f'const result = extendedArray.slice({size // 4}, {size * 3 // 4}); ', source[size // 4:size * 3 // 4])
        mutation = 'const result = extendedArray.slice(); '
        add('fill', 'Fill', mutation + 'result.fill(7); ', [7] * size)
        add('reverse', 'Reverse', mutation + 'result.reverse(); ', source[::-1])
        add('push/batch', 'Push', mutation + f'result.push({size}, {size + 1}, {size + 2}, {size + 3}); ', source + list(range(size, size + 4)))
        add('unshift/batch', 'Unshift', mutation + 'result.unshift(-4, -3, -2, -1); ', [-4, -3, -2, -1] + source)
        add('pop', 'Pop', mutation + f'if (result.pop() != {size - 1}) {{ return 0; }} ', source[:-1])
        add('shift', 'Shift', mutation + 'if (result.shift() != 0) { return 0; } ', source[1:])
        add('clear', 'Clear', mutation + 'result.clear(); ', [])
        add('reserve', 'Reserve', mutation + f'result.reserve({size * 2}); if (result.capacity < {size * 2}) {{ return 0; }} ', source)
        cut = size // 2
        add('splice', 'Splice', mutation + f'const removed = result.splice({cut}, 2, -1, -2, -3); '
            f'if (removed.length != 2 || removed[0] != {cut} || removed[1] != {cut + 1}) {{ return 0; }} ', source[:cut] + [-1, -2, -3] + source[cut + 2:])
        for name, operation in [('map/doubles', 'MapDoubles'), ('filter/doubles', 'FilterDoubles')]:
            prepared = f'extendedDoubles = []; for (let i = 0; i < {size}; i++) {{ extendedDoubles.push(i.toDouble()); }}'
            expression = 'extendedDoubles.map(value => value * 1.5)' if operation == 'MapDoubles' else 'extendedDoubles.filter(value => value.toInt() % 2 == 0)'
            numbers = [v * 3 for v in source] if operation == 'MapDoubles' else [v * 2 for v in source[::2]]
            body = f'const result = {expression}; let total = result.length; '
            body += 'for (let i = 0; i < result.length; i++) { total += (i + 1) * (result[i] * 2.0).toInt(); } return total;'
            add(name, operation, body, expected=checksum(numbers), prepare=prepared)
        prepared = f'extendedPairs = []; for (let i = 0; i < {size}; i++) {{ extendedPairs.push(Pair(first: i, second: i + 1)); }}'
        for name, operation in [('map/structs', 'MapStructs'), ('filter/structs', 'FilterStructs')]:
            expression = 'extendedPairs.map(value => Pair(first: value.first + 1, second: value.second + 1))' if operation == 'MapStructs' else 'extendedPairs.filter(value => value.first % 2 == 0)'
            numbers = [v * 2 + 3 for v in source] if operation == 'MapStructs' else [v * 2 + 1 for v in source[::2]]
            body = f'const result = {expression}; let total = result.length; '
            body += 'for (let i = 0; i < result.length; i++) { const value = result[i]; total += (i + 1) * (value.first + value.second); } return total;'
            add(name, operation, body, expected=checksum(numbers), prepare=prepared)
    return records
