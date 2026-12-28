INSERT INTO manager_roll_calendar(day,kind) VALUES
    ('2026-12-24','workday'),('2026-12-25','workday'),
    ('2026-12-26','holiday'),('2026-12-27','holiday'),('2026-12-28','workday')
ON CONFLICT DO NOTHING;
INSERT INTO manager_roll_parameters VALUES(11,'2026-12-25','DEMO99','USD',100,1)
ON CONFLICT DO NOTHING;
INSERT INTO manager_roll_state VALUES('SIMX','2026-12-25','8001012',11) ON CONFLICT DO NOTHING;
