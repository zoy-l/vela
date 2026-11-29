"""Ordered Set and mutable Map operations with matched ownership and key semantics."""

DECLARATIONS = """
class CollectionObject { id: int; }
struct CollectionPair { id: int; tag: int; }
let collectionInts: int[] = [];
let collectionStrings: string[] = [];
let collectionObjects: CollectionObject[] = [];
let collectionPairs: CollectionPair[] = [];
"""


def collection_cases():
    records = []
    shapes = {
        'integer': ('int', 'i', 'Integer'),
        'string': ('string', 'collectionStrings[i]', 'String'),
        'object': ('CollectionObject', 'collectionObjects[i]', 'Object'),
        'struct': ('CollectionPair', 'collectionPairs[i]', 'Struct'),
        'dynamic': ('dynamic', '(i % 2 == 0 ? i as dynamic : (i.toDouble() as dynamic))', 'Dynamic'),
    }
    for family in ('set', 'map'):
        for shape in shapes:
            if shape != 'integer':
                operations = ['build', 'has_hit', 'has_miss', 'iterate', 'reinsert']
            else:
                operations = ['build', 'duplicates', 'has_hit', 'has_miss', 'delete', 'clear',
                              'iterate', 'reinsert']
                operations += ['union', 'intersection', 'difference'] if family == 'set' else ['get', 'update', 'keys']
            for size in ((64, 4096) if shape == 'integer' else (256,)):
                for operation in operations:
                    key_type, key, key_shape = shapes[shape]
                    insert = lambda owner, expr: f'{owner}.add({expr});' if family == 'set' else f'{owner}.set({expr}, i * 3 + 1);'
                    constructor = f'Set<{key_type}>()' if family == 'set' else f'Map<{key_type}, int>()'
                    populate = {'string': "collectionStrings.push('key' + i.toString());",
                        'object': 'collectionObjects.push(CollectionObject(id: i));',
                        'struct': 'collectionPairs.push(CollectionPair(id: i, tag: 7));'}.get(shape, '')
                    setup = 'collectionStrings = []; collectionObjects = []; collectionPairs = []; '
                    if populate:
                        setup += f'for (let i = 0; i <= {size * 2}; i++) {{ {populate} }}'
                    # 只读操作复用准备好的集合；修改操作在计时内建立并释放独立结果。
                    base = f'const values = {constructor}; for (let i = 0; i < {size}; i++) {{ {insert("values", key)} }} '
                    expected_order = list(range(size))
                    body = base
                    if operation.startswith('has_') or operation == 'get':
                        body = f'for (let i = 0; i < {size}; i++) {{ '
                        query = key if operation != 'has_miss' else key.replace('i', f'(i + {size})') if shape == 'integer' else key.replace('[i]', f'[i + {size}]')
                        if shape == 'dynamic' and operation == 'has_miss':
                            query = f'(i % 2 == 0 ? (i + {size}) as dynamic : ((i + {size}).toDouble() as dynamic))'
                        check = f'!collectionPrepared{len(records)}.has({query})' if operation == 'has_hit' else f'collectionPrepared{len(records)}.has({query})'
                        if operation == 'get':
                            check = f'collectionPrepared{len(records)}.get({query}) != i * 3 + 1'
                        body += f'if ({check}) {{ return 0; }} }} return 42;'
                        field = f'collectionPrepared{len(records)}'
                        setup += f' {field} = {constructor}; for (let i = 0; i < {size}; i++) {{ {insert(field, key)} }}'
                        declaration = f'let {field}: ' + (f'Set<{key_type}>' if family == 'set' else f'Map<{key_type}, int>') + f' = {constructor};'
                    else:
                        declaration = ''
                        if operation == 'duplicates':
                            body += f'for (let i = 0; i < {size}; i++) {{ {insert("values", key)} }} '
                        elif operation in ('delete', 'reinsert'):
                            body += f'for (let i = 0; i < {size}; i += 2) {{ if (!values.delete({key})) {{ return 0; }} }} '
                            expected_order = list(range(1, size, 2))
                            if operation == 'reinsert':
                                body += f'for (let i = 0; i < {size}; i += 2) {{ {insert("values", key)} }} '
                                expected_order += list(range(0, size, 2))
                        elif operation == 'clear':
                            body += 'values.clear(); '
                            expected_order = []
                        elif operation == 'update':
                            body += f'for (let i = 0; i < {size}; i++) {{ values.set(i, i * 2 + 7); }} '
                        elif operation in ('union', 'intersection', 'difference'):
                            body += f'const right = {constructor}; for (let i = {size // 2}; i < {size + size // 2}; i++) {{ right.add(i); }} const combined = values.{operation}(right); '
                            expected_order = list(range(size + size // 2)) if operation == 'union' else list(range(size // 2, size)) if operation == 'intersection' else list(range(size // 2))
                            body += f'if (values.size != {size} || right.size != {size}) {{ return 0; }} '
                        owner = 'combined' if operation in ('union', 'intersection', 'difference') else 'values'
                        keys = family == 'set' or operation == 'keys'
                        projection = f'{owner}.values()' if family == 'set' or not keys else f'{owner}.keys()'
                        body += f'const output = {projection}; if (output.length != {len(expected_order)}) {{ return 0; }} let total = output.length; '
                        # 按预期顺序逐元素校验，避免仅靠加权 checksum 掩盖迭代顺序错误。
                        body += f'for (let rank = 0; rank < output.length; rank++) {{ let i = rank; '
                        if operation in ('delete', 'reinsert'):
                            body += f'i = rank < {size // 2} ? rank * 2 + 1 : (rank - {size // 2}) * 2; '
                        elif operation == 'intersection':
                            body += f'i += {size // 2}; '
                        expected_value = key if keys else 'i * 2 + 7' if operation == 'update' else 'i * 3 + 1'
                        body += f'if (output[rank] != {expected_value}) {{ return 0; }} total += (rank + 1) * (i + 1); }} return total;'
                    expected = 42 if operation.startswith('has_') or operation == 'get' else len(expected_order) + sum((rank + 1) * (value + 1) for rank, value in enumerate(expected_order))
                    records.append(dict(name=f'containers/{family}_ops/{operation}/{shape}/{size}',
                        kind='Collection', operation=''.join(word.title() for word in operation.split('_')),
                        size=size, expected=expected, setup=setup, body=body,
                        declarations=declaration, key_shape=key_shape, family='Collections', collection_type=family.title()))
    records += [dict(name='containers/set_ops/NaN_zero', kind='Collection', operation='NaN', size=5, expected=42, setup='',
        body='const nan = Math.pow(-1.0, 0.5); const values = Set<double>(); '
             'if (!values.add(nan) || values.add(nan) || !values.add(0.0) || values.add(-0.0) || '
             '!values.add(1.0) || values.size != 3 || !values.has(nan) || !values.has(-0.0)) { return 0; } '
             'const ordered = values.values(); return ordered.length == 3 && ordered[0] != ordered[0] && ordered[1] == 0.0 && ordered[2] == 1.0 ? 42 : 0;',
        key_shape='Double', family='Collections', collection_type='Set'),
        dict(name='containers/set_ops/numeric_kinds', kind='Collection', operation='NumericKinds', size=4, expected=42, setup='',
             body='const values = Set<dynamic>(); values.add(1); values.add(1.0); values.add(0); values.add(-0.0); '
                  'return values.size == 4 && values.has(1) && values.has(1.0) && values.has(0) && values.has(0.0) ? 42 : 0;',
             key_shape='Dynamic', family='Collections', collection_type='Set')]
    return records
