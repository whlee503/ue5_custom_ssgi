"""
Custom SSGI 자동 측정 하네스.

게임(-game)을 띄운 뒤 콘솔에서 실행한다:
    UnrealEditor.exe Test4.uproject /Game/NewMap1 -game -windowed -ResX=1920 -ResY=1080
        -ExecCmds="py <이 파일 경로> [--label=이름] [--fov=도] [--shots=final,gi_only,...] [--profiles=N]"

인자:
  --label  스크린샷 하위 폴더 이름 (Saved/Screenshots/SSGIBench/<label>/). 모드별 비교 측정에 쓴다.
  --fov    카메라 수평 FOV(도). 기본은 PlayerStart 카메라 그대로(90).
  --shots  찍을 스크린샷 이름 목록 (기본: 전부). 다른 GI 모드는 final만 의미가 있다.
  --profiles  ProfileGPU 횟수 (기본 5)
  --gi     none | lumen | ssgi. 맵의 포스트 프로세스 볼륨이 GI 방식을 덮어쓰고 있어서
           r.DynamicGlobalIlluminationMethod 콘솔 변수는 무시된다. 볼륨 설정을 직접 바꾼다.
측정 모드(GI 방식 등)는 -ExecCmds에서 py 앞에 콘솔 명령으로 지정한다.

하는 일 (프레임 기준 스케줄):
  1. 셰이더 워밍업과 GI 수렴을 기다린다.
  2. ProfileGPU를 여러 번 찍어 로그에 패스별 GPU 시간을 남긴다 (Tools/parse_profilegpu.py로 집계).
  3. 디버그 뷰별 스크린샷을 Saved/Screenshots/SSGIBench/ 에 저장한다.
  4. 종료한다.

카메라는 PlayerStart에서 시작하고, 시작하자마자 플레이어 입력(시점/이동)을 막는다.
-game 창은 마우스를 잡으므로, 막지 않으면 측정 중 마우스가 움직이면 실행마다 화면이 달라진다.
측정할 때마다 카메라 위치를 로그에 남겨 같은 화면인지 확인할 수 있게 한다.
"""

import os
import sys
import unreal


def parse_args(argv):
    args = {}
    for arg in argv[1:]:
        if arg.startswith("--") and "=" in arg:
            key, value = arg[2:].split("=", 1)
            args[key] = value
    return args


ARGS = parse_args(sys.argv)
FOV = float(ARGS["fov"]) if "fov" in ARGS else None
GI_METHODS = {
    "none": unreal.DynamicGlobalIlluminationMethod.NONE,
    "lumen": unreal.DynamicGlobalIlluminationMethod.LUMEN,
    "ssgi": unreal.DynamicGlobalIlluminationMethod.SCREEN_SPACE,
}
GI_METHOD = GI_METHODS[ARGS["gi"]] if "gi" in ARGS else None

WARMUP_FRAMES = 600          # 셰이더 컴파일 대기 + 누적 수렴
PROFILE_COUNT = int(ARGS.get("profiles", 5))  # ProfileGPU 횟수 (중앙값을 쓰기 위해 여러 번, --profiles로 변경)
PROFILE_INTERVAL = 30        # ProfileGPU 사이 간격 (프레임)
SETTLE_FRAMES = 120          # 디버그 뷰 전환 후 스크린샷까지 대기 (뷰 전환은 출력만 바꾸지만 여유를 둔다)

SHOT_DIR = os.path.join(unreal.Paths.project_saved_dir(), "Screenshots", "SSGIBench", ARGS.get("label", ""))
# (파일 이름, 실행할 명령들)
SHOTS = [
    ("final", ["r.CustomSSGI.DebugView 0"]),
    ("gi_only", ["r.CustomSSGI.DebugView 2"]),
    ("raw_1spp", ["r.CustomSSGI.DebugView 1"]),
    ("variance", ["r.CustomSSGI.DebugView 7"]),
    ("ssgi_off", ["r.CustomSSGI.DebugView 0", "r.CustomSSGI.Enable 0"]),
]


def build_schedule():
    schedule = []
    frame = 1
    # 측정 조건 고정: VSync/프레임 제한 끔, ProfileGPU 출력은 파싱하기 쉬운 ASCII 표로
    # r.RDG.Events 3: ProfileGPU 표에 RDG 패스 이름(CustomSSGI_Temporal 등)까지 나오게 한다
    for cmd in ["r.VSync 0", "t.MaxFPS 0", "r.RDG.Events 3", "r.ProfileGPU.UnicodeOutput 0",
                "r.ProfileGPU.ShowStats 0", "r.ProfileGPU.ShowPercentColumn 0",
                "r.CustomSSGI.DebugView 0"]:
        schedule.append((frame, cmd))

    frame = WARMUP_FRAMES
    for _ in range(PROFILE_COUNT):
        schedule.append((frame, "ProfileGPU"))
        frame += PROFILE_INTERVAL

    wanted = ARGS["shots"].split(",") if "shots" in ARGS else None
    for name, cmds in SHOTS:
        if wanted is not None and name not in wanted:
            continue
        for cmd in cmds:
            schedule.append((frame, cmd))
        frame += SETTLE_FRAMES
        path = os.path.abspath(os.path.join(SHOT_DIR, name + ".png")).replace("\\", "/")
        schedule.append((frame, 'HighResShot 1 filename="{}"'.format(path)))
        frame += 10

    schedule.append((frame + 30, "quit"))
    return schedule


class Runner:
    def __init__(self):
        self.frame = 0
        self.input_locked = False
        self.schedule = build_schedule()
        self.handle = unreal.register_slate_post_tick_callback(self.tick)
        unreal.log("[SSGIBench] started, {} scheduled commands".format(len(self.schedule)))

    @staticmethod
    def world_context():
        # HighResShot 같은 명령은 뷰포트(GameViewportClient)를 거쳐야 실행되므로,
        # 월드 컨텍스트 없이(None) 보내면 무시된다. 로컬 플레이어 컨트롤러를 통해 보낸다.
        # (ObjectIterator는 클래스 기본 객체 Default__PlayerController도 돌려주므로 건너뛴다)
        for controller in unreal.ObjectIterator(unreal.PlayerController):
            if not controller.get_name().startswith("Default__") and controller.get_world() is not None:
                return controller
        unreal.log_warning("[SSGIBench] no player controller found, sending command without world context")
        return None

    def lock_input(self, controller):
        if self.input_locked or controller is None:
            return
        controller.set_ignore_look_input(True)
        controller.set_ignore_move_input(True)
        self.input_locked = True
        unreal.log("[SSGIBench] player input locked")
        if GI_METHOD is not None:
            self.set_gi_method(controller.get_world())
        if FOV is not None:
            # APlayerController::FOV 콘솔 명령 (카메라 매니저의 고정 FOV를 바꾼다)
            unreal.SystemLibrary.execute_console_command(controller, "fov {}".format(FOV))

    @staticmethod
    def set_gi_method(world):
        for volume in unreal.GameplayStatics.get_all_actors_of_class(world, unreal.PostProcessVolume):
            settings = volume.get_editor_property("settings")
            unreal.log("[SSGIBench] {}: GI override {} {} -> {}".format(
                volume.get_name(),
                settings.get_editor_property("override_dynamic_global_illumination_method"),
                settings.get_editor_property("dynamic_global_illumination_method"), GI_METHOD))
            settings.set_editor_property("override_dynamic_global_illumination_method", True)
            settings.set_editor_property("dynamic_global_illumination_method", GI_METHOD)
            volume.set_editor_property("settings", settings)

    @staticmethod
    def log_camera(controller):
        if controller is None or controller.player_camera_manager is None:
            return
        camera = controller.player_camera_manager
        unreal.log("[SSGIBench] camera location {} rotation {} fov {:.1f}".format(
            camera.get_camera_location(), camera.get_camera_rotation(), camera.get_fov_angle()))

    def tick(self, delta_seconds):
        self.frame += 1
        controller = self.world_context() if (not self.input_locked or self.schedule) else None
        self.lock_input(controller)
        while self.schedule and self.schedule[0][0] <= self.frame:
            _, cmd = self.schedule.pop(0)
            unreal.log("[SSGIBench] frame {}: {}".format(self.frame, cmd))
            if cmd == "ProfileGPU" or cmd.startswith("HighResShot"):
                self.log_camera(controller)
            unreal.SystemLibrary.execute_console_command(controller, cmd)
        if not self.schedule:
            unreal.unregister_slate_post_tick_callback(self.handle)


os.makedirs(SHOT_DIR, exist_ok=True)
unreal.log("[SSGIBench] args {}".format(ARGS))
_runner = Runner()
