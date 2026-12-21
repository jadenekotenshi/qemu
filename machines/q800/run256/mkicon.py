# Writes icon256.r: the own icon of Run in 256 Colors (a screen that says
# 256), black and white, ICN# and ics#.
F = {'2': ['.###.', '#...#', '....#', '...#.', '..#..', '.#...', '#####'],
     '5': ['#####', '#....', '####.', '....#', '....#', '#...#', '.###.'],
     '6': ['..##.', '.#...', '#....', '####.', '#...#', '#...#', '.###.']}

def icon(n, screen, stand, text):
    ic = [[0] * n for _ in range(n)]
    mk = [[0] * n for _ in range(n)]
    x0, y0, x1, y1 = screen
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            mk[y][x] = 1
            if y in (y0, y1) or x in (x0, x1) or (n == 32 and (y in (y0 + 1, y1 - 1) or x in (x0 + 1, x1 - 1))):
                ic[y][x] = 1
    sx0, sy0, sx1, sy1 = stand
    for y in range(sy0, sy1 + 1):
        for x in range(sx0, sx1 + 1):
            ic[y][x] = mk[y][x] = 1
    if text:
        tx, ty = text
        for i, ch in enumerate('256'):
            for r, row in enumerate(F[ch]):
                for c, p in enumerate(row):
                    if p == '#':
                        ic[ty + r][tx + i * 6 + c] = 1
    def hexrows(a):
        out = []
        for row in a:
            v = 0
            for p in row:
                v = v << 1 | p
            out.append('%0*X' % (n // 4, v))
        return out
    return hexrows(ic) + hexrows(mk)

def emit(t, rows, per):
    s = ["data '%s' (128) {" % t]
    for i in range(0, len(rows), per):
        s.append('\t$"%s"' % ' '.join(rows[i:i + per]))
    s.append('};')
    return s

out = ['/* Run in 256 Colors: its own icon, made by mkicon.py */']
out += emit('ICN#', icon(32, (1, 3, 30, 24), (11, 25, 20, 28), (8, 10)), 8)
out += emit('ics#', icon(16, (1, 2, 14, 11), (5, 12, 10, 13), None), 8)
open('icon256.r', 'w').write('\n'.join(out) + '\n')
