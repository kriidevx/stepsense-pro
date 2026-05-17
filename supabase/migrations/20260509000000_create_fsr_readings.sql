CREATE TABLE public.fsr_readings (
  id            uuid        PRIMARY KEY DEFAULT gen_random_uuid(),
  created_at    timestamptz NOT NULL DEFAULT now(),
  session_id    uuid        NOT NULL,

  -- Raw ADC values (0–4095) from ESP32 analogRead()
  s1_big_toe    integer     NOT NULL CHECK (s1_big_toe    BETWEEN 0 AND 4095),
  s2_second_toe integer     NOT NULL CHECK (s2_second_toe BETWEEN 0 AND 4095),
  s3_ball_in    integer     NOT NULL CHECK (s3_ball_in    BETWEEN 0 AND 4095),
  s4_ball_out   integer     NOT NULL CHECK (s4_ball_out   BETWEEN 0 AND 4095),
  s5_midfoot    integer     NOT NULL CHECK (s5_midfoot    BETWEEN 0 AND 4095),
  s6_heel       integer     NOT NULL CHECK (s6_heel       BETWEEN 0 AND 4095),

  -- Converted pressure values in kPa (computed on ESP32 before upload)
  s1_kpa        numeric(6,2) NOT NULL,
  s2_kpa        numeric(6,2) NOT NULL,
  s3_kpa        numeric(6,2) NOT NULL,
  s4_kpa        numeric(6,2) NOT NULL,
  s5_kpa        numeric(6,2) NOT NULL,
  s6_kpa        numeric(6,2) NOT NULL,

  -- FSM gait state from edge detection on ESP32
  gait_state    text        NOT NULL DEFAULT 'STANCE'
                            CHECK (gait_state IN ('STANCE','SWING','HEEL_STRIKE','TOE_OFF')),

  step_count    integer     NOT NULL DEFAULT 0 CHECK (step_count >= 0)
);

-- RLS off — ESP32 writes directly with anon key
ALTER TABLE public.fsr_readings DISABLE ROW LEVEL SECURITY;

-- Index for fast session queries
CREATE INDEX fsr_readings_session_id_idx ON public.fsr_readings (session_id, created_at DESC);
