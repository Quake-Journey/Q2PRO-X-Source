#!/usr/bin/env python3
"""Item animation (cl_item_jelly_*): one catalog for the menu pages and the
CVAR help rows.

Writes
  - the generated page block in src/client/ui/q2pro-x.menu2 (between the
    GENERATED item_jelly markers; re-run tools/gen_mp_menu.py afterwards);
  - src/client/q2prox_cvar_info_item_jelly.inc (rows included by
    src/client/q2prox_cvar_info_q2prox.c).
The settings themselves are registered by src/client/item_jelly.c from the
same names; --check fails when either output is stale or when the catalog and
item_jelly.c disagree on categories, settings, defaults or ranges.

usage: gen_item_jelly.py [--check]"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MENU = ROOT / 'src/client/ui/q2pro-x.menu2'
INC = ROOT / 'src/client/q2prox_cvar_info_item_jelly.inc'
CSRC = ROOT / 'src/client/item_jelly.c'
BEGIN = '// >>> GENERATED item_jelly (tools/gen_item_jelly.py) - do not edit by hand'
END = '// <<< GENERATED item_jelly'
ANCHOR = 'begin q2prox_world_style'

GROUPS = [
    # key, EN, RU, EN hint, RU hint
    ('health', 'Health', 'Здоровье', 'Stimpacks, medium and large health, mega health.',
     'Малые, средние и большие аптечки, мега-здоровье.'),
    ('armor', 'Armor', 'Броня', 'Armor shards, the three armors, power screen and power shield.',
     'Осколки брони, три вида брони, энергетический экран и щит.'),
    ('weapons', 'Weapons', 'Оружие', 'The nine weapon pickups lying on the map.',
     'Девять видов оружия, лежащего на карте.'),
    ('other', 'Ammo, powerups, keys', 'Патроны, пауэрапы, ключи',
     'All six ammo boxes; powerups (quad, invulnerability, silencer, rebreather, environment suit, '
     'adrenaline, bandolier, backpack); keys.',
     'Все шесть видов патронов; пауэрапы (квад, неуязвимость, глушитель, ребризер, защитный костюм, '
     'адреналин, патронташ, рюкзак); ключи.'),
]

CATEGORIES = [
    # suffix, group, EN, RU
    ('health_small', 'health', 'Health small', 'Малое здоровье'),
    ('health_medium', 'health', 'Health medium', 'Среднее здоровье'),
    ('health_large', 'health', 'Health large', 'Большое здоровье'),
    ('health_mega', 'health', 'Health mega', 'Мега-здоровье'),
    ('armor_shard', 'armor', 'Armor shard', 'Осколок брони'),
    ('armor_jacket', 'armor', 'Armor jacket', 'Зелёная броня'),
    ('armor_combat', 'armor', 'Armor combat', 'Жёлтая броня'),
    ('armor_body', 'armor', 'Armor body', 'Красная броня'),
    ('armor_screen', 'armor', 'Armor screen', 'Энергетический экран'),
    ('armor_shield', 'armor', 'Armor shield', 'Энергетический щит'),
    ('shotgun', 'weapons', 'Shotgun', 'Дробовик'),
    ('sshotgun', 'weapons', 'Super shotgun', 'Супердробовик'),
    ('machinegun', 'weapons', 'Machinegun', 'Пулемёт'),
    ('chaingun', 'weapons', 'Chaingun', 'Чейнган'),
    ('grenade_launcher', 'weapons', 'Grenade launcher', 'Гранатомёт'),
    ('rocket_launcher', 'weapons', 'Rocket launcher', 'Ракетница'),
    ('hyperblaster', 'weapons', 'Hyperblaster', 'Гипербластер'),
    ('railgun', 'weapons', 'Railgun', 'Railgun'),
    ('bfg', 'weapons', 'BFG10K', 'BFG10K'),
    ('ammo', 'other', 'Ammo', 'Патроны'),
    ('powerup', 'other', 'Powerups', 'Пауэрапы'),
    ('key', 'other', 'Keys', 'Ключи'),
]

# suffix, default, lo, hi, step, page, EN label, RU label, menu value format, display scale,
# EN help, RU help
SETTINGS = [
    ('amount', '0', '0', '1', '0.05', 'main', 'Amount', 'Сила', '%d%%', '100',
     'overall strength of the hop and squash; 0 = off for this category. It scales the size of the motion, not its speed',
     'общая сила подскока и сплющивания; 0 = выключено для этой категории. Меняет размер движения, а не его скорость'),
    ('height', '1', '0', '10', '0.5', 'main', 'Height', 'Высота', '%.1f', None,
     'requested rise in world units, up to 10. The safety limit (at most 2 units sideways and the rise plus 4 units upward beyond the ordinary model) may lower it for tall items',
     'желаемая высота подъёма в единицах мира, до 10. Ограничение безопасности (не больше 2 единиц вбок и подъём плюс 4 единицы вверх за обычной моделью) может уменьшить её у высоких предметов'),
    ('rise', '0.25', '0.10', '1.0', '0.05', 'motion', 'Rise time, s', 'Подъём, с', '%.2f', None,
     'ascent duration, seconds', 'длительность подъёма, секунды'),
    ('apex', '0.08', '0', '0.5', '0.02', 'motion', 'Pause at the top, s', 'Пауза наверху, с', '%.2f', None,
     'pause at the top, seconds', 'пауза в верхней точке, секунды'),
    ('fall', '0.20', '0.10', '1.0', '0.05', 'motion', 'Fall time, s', 'Падение, с', '%.2f', None,
     'descent duration, seconds', 'длительность падения, секунды'),
    ('settle', '0.50', '0.15', '2.0', '0.05', 'motion', 'Settle time, s', 'Успокоение, с', '%.2f', None,
     'landing recovery and wobble duration, seconds', 'восстановление после приземления и дрожание, секунды'),
    ('rest', '2', '0.25', '10', '0.25', 'motion', 'Rest between hops, s', 'Отдых между прыжками, с', '%.2f', None,
     'quiet time before the next hop, seconds', 'время покоя до следующего прыжка, секунды'),
    ('rise_squash', '0.06', '0', '0.15', '0.01', 'shape', 'Squash on the way up', 'Сжатие при подъёме', '%d%%', '100',
     'gentle vertical compression on the way up', 'мягкое сжатие по высоте при подъёме'),
    ('fall_stretch', '0.08', '0', '0.15', '0.01', 'shape', 'Stretch on the way down', 'Вытягивание при падении', '%d%%', '100',
     'vertical stretch on the way down', 'вытягивание по высоте при падении'),
    ('land_squash', '0.12', '0', '0.20', '0.01', 'shape', 'Landing squash', 'Сплющивание при приземлении', '%d%%', '100',
     'brief flattening on landing', 'короткое сплющивание при приземлении'),
    ('wobble', '0.03', '0', '0.08', '0.01', 'shape', 'Wobble', 'Дрожание', '%d%%', '100',
     'small shape wobble after landing, without moving sideways', 'лёгкое дрожание формы после приземления, без сдвига в сторону'),
    ('wobble_hz', '3', '1', '6', '0.5', 'shape', 'Wobble frequency, Hz', 'Частота дрожания, Гц', '%.1f', None,
     'wobble frequency, hertz', 'частота дрожания, герц'),
    ('damping', '6', '2', '12', '1', 'shape', 'Wobble damping', 'Затухание дрожания', '%d', None,
     'how fast the wobble dies out, per second', 'как быстро затухает дрожание, в секунду'),
]

GROUP_OF = {g[0]: g for g in GROUPS}


def q(s):
    return '"' + s + '"'


def defaults_text(d, lo, hi, ru=False):
    word = 'по умолчанию' if ru else 'default'
    if d == '0' and lo == '0':
        return '%s..%s (%s 0 = %s)' % (lo, hi, word, 'выключено' if ru else 'off')
    return '%s..%s (%s %s)' % (lo, hi, word, d)


def range_row(cat, s):
    suffix, d, lo, hi, step, page, en, ru, fmt, scale, hen, hru = s
    cv = 'cl_item_jelly_%s_%s' % (cat[0], suffix)
    opts = ['range', '--live', '--format', q(fmt)]
    if scale:
        opts += ['--display-scale', scale]
    if suffix == 'amount':
        opts += ['--zero-label', q('Off'), '--zero-label-ru', q('Выключено')]
    opts += ['--status', q('%s: %s.' % (cat[2], hen[0].upper() + hen[1:])),
             '--status-ru', q('%s: %s.' % (cat[3], hru[0].upper() + hru[1:])),
             '--name-ru', q(ru), q(en), cv, lo, hi, step]
    return '    ' + ' '.join(opts)


def amount_row(cat):
    s = SETTINGS[0]
    cv = 'cl_item_jelly_%s_amount' % cat[0]
    return ('    range --live --format "%%d%%%%" --display-scale 100 --zero-label "Off" --zero-label-ru "Выключено"'
            ' --status %s --status-ru %s --name-ru %s %s %s 0 1 0.05'
            % (q('%s: animation strength; Off = this item does not move.' % cat[2]),
               q('%s: сила анимации; «Выключено» — этот предмет не двигается.' % cat[3]),
               q(cat[3]), q(cat[2]), cv))


def page_name(cat, child=None):
    return 'q2prox_item_jelly_%s%s' % (cat[0], '_' + child if child else '')


def menu_block():
    L = []
    a = L.append
    # root
    a('begin q2prox_item_jelly')
    a('    title "Item animation"')
    a('    title-ru "Анимация предметов"')
    a('    style --no-compact')
    a('    blank --name-ru "Предметы на карте мягко подпрыгивают, как желе." "Pickups on the map hop softly, like jelly."')
    a('    blank --name-ru "Включите анимацию и задайте силу нужным предметам." "Turn it on, then give the items you want a strength."')
    a('    blank --name-ru "Прыгают предметы, которые видно с вашего места на карте." "Pickups that can be seen from where you stand hop."')
    a('    section --name-ru "Основное" "General"')
    a('    toggle --live --status %s --status-ru %s --name-ru "Включить" --items-ru "Нет|Да" "Enable" cl_item_jelly'
      % (q('Turns Item animation on. On its own it moves nothing: every item starts at strength Off. Saved for every mod and server.'),
         q('Включает анимацию предметов. Сама по себе ничего не двигает: у каждого предмета сила «Выключено». Сохраняется для всех модов и серверов.')))
    a('    range --live --format "%%d%%%%" --display-scale 100 --status %s --status-ru %s --name-ru "Разброс по времени" "Timing spread" cl_item_jelly_phase_spread 0 1 0.05'
      % (q('0%: every item hops at the same moment. 100%: items hop at different moments. Fixed per item, never random.'),
         q('0%: все предметы прыгают одновременно. 100%: в разное время. Своё для каждого предмета, не случайно.')))
    a('    section --name-ru "Предметы" "Items"')
    for g in GROUPS:
        a('    action --align --status %s --status-ru %s --name-ru %s %s pushmenu q2prox_item_jelly_g_%s'
          % (q(g[3]), q(g[4]), q(g[2] + '...'), q(g[1] + '...'), g[0]))
    a('    blank')
    a('    action --align --refresh --status %s --status-ru %s --name-ru "Сбросить настройки" "Reset settings" cl_item_jelly_reset'
      % (q('Return every item animation setting to its default (every item Off). Enable, highlights, bloom, model scale and lighting are not changed.'),
         q('Вернуть все настройки анимации предметов к значениям по умолчанию (все предметы «Выключено»). «Включить», подсветка, свечение, масштаб моделей и освещение не меняются.')))
    a('    action --align --name-ru "Назад" "Back" popmenu')
    a('end')
    a('')
    # groups
    for g in GROUPS:
        cats = [c for c in CATEGORIES if c[1] == g[0]]
        a('begin q2prox_item_jelly_g_%s' % g[0])
        a('    title %s' % q('Item animation: ' + g[1]))
        a('    title-ru %s' % q('Анимация предметов: ' + g[2]))
        a('    style --no-compact')
        a('    blank --name-ru %s %s' % (q(g[4]), q(g[3])))
        a('    section --name-ru "Сила" "Strength"')
        for c in cats:
            a(amount_row(c))
        a('    section --name-ru "Подробнее" "Details"')
        for c in cats:
            a('    action --align --status %s --status-ru %s --name-ru %s %s pushmenu %s'
              % (q('%s: height, motion, shape and landing.' % c[2]),
                 q('%s: высота, движение, форма и приземление.' % c[3]),
                 q(c[3] + '...'), q(c[2] + '...'), page_name(c)))
        a('    action --align --name-ru "Назад" "Back" popmenu')
        a('end')
        a('')
    # categories and their children
    for c in CATEGORIES:
        a('begin %s' % page_name(c))
        a('    title %s' % q('Item animation: ' + c[2]))
        a('    title-ru %s' % q('Анимация предметов: ' + c[3]))
        a('    style --no-compact')
        a('    section --name-ru %s %s' % (q(c[3]), q(c[2])))
        for s in SETTINGS:
            if s[5] == 'main':
                a(range_row(c, s))
        a('    action --align --status %s --status-ru %s --name-ru "Движение..." "Motion..." pushmenu %s'
          % (q('%s: timing of rise, pause, fall, settle and rest.' % c[2]),
             q('%s: время подъёма, паузы, падения, успокоения и отдыха.' % c[3]), page_name(c, 'motion')))
        a('    action --align --status %s --status-ru %s --name-ru "Форма и приземление..." "Shape and landing..." pushmenu %s'
          % (q('%s: squash, stretch and wobble.' % c[2]),
             q('%s: сжатие, вытягивание и дрожание.' % c[3]), page_name(c, 'shape')))
        a('    blank')
        a('    action --align --refresh --status %s --status-ru %s --name-ru "Сбросить этот предмет" "Reset this item" cl_item_jelly_reset_category %s'
          % (q('Return %s to its defaults (strength Off). Other items are not changed.' % c[2]),
             q('Вернуть «%s» к значениям по умолчанию (сила «Выключено»). Другие предметы не меняются.' % c[3]), c[0]))
        a('    action --align --name-ru "Назад" "Back" popmenu')
        a('end')
        a('')
        for child, en, ru in (('motion', 'Motion', 'Движение'), ('shape', 'Shape and landing', 'Форма и приземление')):
            a('begin %s' % page_name(c, child))
            a('    title %s' % q('%s: %s' % (c[2], en)))
            a('    title-ru %s' % q('%s: %s' % (c[3], ru)))
            a('    style --no-compact')
            a('    section --name-ru %s %s' % (q('%s: %s' % (c[3], ru.lower())), q('%s: %s' % (c[2], en.lower()))))
            for s in SETTINGS:
                if s[5] == child:
                    a(range_row(c, s))
            a('    blank')
            a('    action --align --name-ru "Назад" "Back" popmenu')
            a('end')
            a('')
    return L


def info_rows():
    R = ['/* GENERATED by tools/gen_item_jelly.py from its catalog - do not edit by hand.',
         ' * Item animation (cl_item_jelly_*): src/client/item_jelly.c. */']

    def row(name, en, ven, ru, vru):
        esc = lambda t: t.replace('\\', '\\\\').replace('"', '\\"')
        R.append('    { "%s",' % name)
        R.append('      "%s",' % esc(en))
        R.append('      "%s", QX,' % esc(ven))
        R.append('      "%s",' % esc(ru))
        R.append('      "%s" },' % esc(vru))

    row('cl_item_jelly',
        'Item animation master switch: pickups on the map hop softly like jelly. On its own it moves nothing: every category starts at amount 0 (off). A pickup animates while the map lets it be seen from where you stand, whichever way you look (the same map visibility the game draws by); one the map hides stays still and costs next to nothing. It rises at most 10 units (less under a lower ceiling) and grows at most 2 units sideways. Saved for every mod and server.',
        '0 = off (default) | 1 = on',
        'Анимация предметов, общий переключатель: предметы на карте мягко подпрыгивают, как желе. Сам по себе ничего не двигает: у каждой категории сила 0 (выключено). Предмет анимируется, пока карта позволяет увидеть его с вашего места, куда бы вы ни смотрели (та же видимость карты, по которой игра рисует); скрытый картой предмет стоит и почти ничего не стоит. Поднимается не больше чем на 10 единиц (под низким потолком меньше) и расширяется вбок не больше чем на 2. Сохраняется для всех модов и серверов.',
        '0 = выкл. (по умолчанию) | 1 = вкл.')
    row('cl_item_jelly_phase_spread',
        'Item animation: how far apart in time different pickups hop. 0 = all at the same moment, 1 = spread over the whole cycle. Fixed per pickup (map, entity, model and spot), never random per frame or camera.',
        '0..1 (default 1)',
        'Анимация предметов: насколько по-разному во времени прыгают разные предметы. 0 = все одновременно, 1 = вразброс по всему циклу. Своё для каждого предмета (карта, объект, модель и место), никогда не случайно по кадрам или камере.',
        '0..1 (по умолчанию 1)')
    for c in CATEGORIES:
        g = GROUP_OF[c[1]]
        extra_en = extra_ru = ''
        if c[0] == 'powerup':
            extra_en = ' Covers quad damage, invulnerability, silencer, rebreather, environment suit, adrenaline, bandolier and backpack.'
            extra_ru = ' Включает квад, неуязвимость, глушитель, ребризер, защитный костюм, адреналин, патронташ и рюкзак.'
        elif c[0] == 'ammo':
            extra_en = ' Covers all six ammo boxes.'
            extra_ru = ' Включает все шесть видов патронов.'
        for s in SETTINGS:
            suffix, d, lo, hi, step, page, en, ru, fmt, scale, hen, hru = s
            row('cl_item_jelly_%s_%s' % (c[0], suffix),
                'Item animation, %s: %s.%s' % (c[2], hen, extra_en if suffix == 'amount' else ''),
                defaults_text(d, lo, hi),
                'Анимация предметов, «%s»: %s.%s' % (c[3], hru, extra_ru if suffix == 'amount' else ''),
                defaults_text(d, lo, hi, ru=True))
    row('gl_item_pose_debug',
        'Item animation developer check: 1 = every frame, check that each animated model stays inside the area of its cycle and that every draw of a pickup uses one pose; totals in cl_item_jelly_status. Not for play.',
        '0 = off (default) | 1 = on',
        'Проверка анимации предметов для разработчиков: 1 = в каждом кадре проверять, что анимированная модель не выходит за область своего цикла и что все отрисовки предмета используют одну позу; итоги в cl_item_jelly_status. Не для игры.',
        '0 = выкл. (по умолчанию) | 1 = вкл.')
    return R


def check_against_source(errs):
    src = CSRC.read_text(encoding='utf-8')
    for c in CATEGORIES:
        if '"%s"' % c[0] not in src:
            errs.append('item_jelly.c lacks category %s' % c[0])
    for s in SETTINGS:
        m = re.search(r'\{\s*"%s",\s*"([^"]+)",\s*([^,]+),\s*([^ }]+)\s*\}' % s[0], src)
        if not m:
            errs.append('item_jelly.c lacks setting %s' % s[0])
            continue
        d, lo, hi = m.group(1), m.group(2).strip(), m.group(3).strip()
        num = lambda t: float(t.rstrip('f').replace('ITEM_POSE_MAX_LIFT', '10'))
        if float(d) != float(s[1]) or num(lo) != float(s[2]) or num(hi) != float(s[3]):
            errs.append('setting %s: catalog %s %s..%s vs item_jelly.c %s %s..%s' % (s[0], s[1], s[2], s[3], d, lo, hi))


def main():
    check = '--check' in sys.argv[1:]
    errs = []
    menu_raw = MENU.read_bytes().decode('utf-8')
    nl = '\r\n' if '\r\n' in menu_raw else '\n'
    block = nl.join([BEGIN] + menu_block() + [END]) + nl
    if BEGIN in menu_raw:
        i = menu_raw.index(BEGIN)
        j = menu_raw.index(END, i) + len(END)
        if menu_raw[j:j + len(nl)] == nl:
            j += len(nl)
        new_menu = menu_raw[:i] + block + menu_raw[j:]
    else:
        k = menu_raw.index(ANCHOR)
        new_menu = menu_raw[:k] + block + nl + menu_raw[k:]
    inc = '\n'.join(info_rows()) + '\n'
    check_against_source(errs)
    for line in block.split(nl):
        if len(line.encode('utf-8')) > 1023:
            errs.append('menu line over 1023 bytes: %s' % line[:80])
    if check:
        if new_menu != menu_raw:
            errs.append('q2pro-x.menu2 item_jelly block is stale (run tools/gen_item_jelly.py)')
        if not INC.exists() or INC.read_text(encoding='utf-8') != inc:
            errs.append('%s is stale (run tools/gen_item_jelly.py)' % INC.name)
    else:
        MENU.write_bytes(new_menu.encode('utf-8'))
        INC.write_bytes(inc.encode('utf-8'))
    pages = sum(1 for l in block.split(nl) if l.startswith('begin '))
    rows = sum(1 for l in inc.split('\n') if l.startswith('    { "'))
    for e in errs:
        print('FAIL:', e)
    print('item_jelly: %d pages, %d help rows%s -> %s'
          % (pages, rows, ' (check)' if check else '', 'RED' if errs else 'GREEN'))
    return 1 if errs else 0


if __name__ == '__main__':
    sys.exit(main())
