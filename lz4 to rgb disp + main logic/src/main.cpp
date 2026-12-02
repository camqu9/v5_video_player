#include "main.h"
#include "pros/abstract_motor.hpp"
#include "pros/misc.h"
#include "pros/misc.hpp"
#include "pros/motor_group.hpp"
#include "pros/motors.hpp"
#include "pros/rtos.hpp"
#include "v5p.hpp"
#include "lemlib/api.hpp"
#include "pros/ai_vision.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include "pros/adi.hpp"
#include "pros/optical.hpp"
#include <atomic>
#include <cctype>
#include <string>
#include <vector>

V5P furry;
static pros::Task* video_task = nullptr;
static std::atomic<bool> video_stop_requested{false};
static std::atomic<bool> video_playlist_running{false};

static bool has_video_ext(const std::string& name) {
    auto ends_with_ci = [&](const char* suffix, std::size_t slen) {
        if (name.size() < slen) return false;
        std::string ext = name.substr(name.size() - slen);
        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return ext == suffix;
    };
    return ends_with_ci(".v5p", 4) || ends_with_ci(".v5y", 4) || ends_with_ci(".v5p2", 5);
}

static std::vector<std::string> list_sd_root_files() {
    std::vector<char> buf(4096, '\0');
    const char* root_candidates[] = {"/", "", "\\"};
    bool listed = false;
    for (const char* root : root_candidates) {
        std::fill(buf.begin(), buf.end(), '\0');
        std::int32_t rc = pros::usd::list_files(root, buf.data(), static_cast<std::int32_t>(buf.size() - 1));
        if (rc != PROS_ERR && rc > 0 && buf[0] != '\0') {
            listed = true;
            break;
        }
    }
    if (!listed) {
        return {};
    }

    std::vector<std::string> all_files;
    std::vector<std::string> video_files;
    std::size_t start = 0;
    const std::string listing(buf.data());
    while (start < listing.size()) {
        std::size_t end = listing.find('\n', start);
        if (end == std::string::npos) end = listing.size();
        std::string name = listing.substr(start, end - start);
        start = end + 1;

        while (!name.empty() && (name.back() == '\r' || name.back() == ' ' || name.back() == '\t')) {
            name.pop_back();
        }
        while (!name.empty() && (name.front() == ' ' || name.front() == '\t' || name.front() == '/' || name.front() == '\\')) {
            name.erase(name.begin());
        }
        if (name.empty() || name[0] == '.') continue;

        std::string full_path = "/usd/" + name;
        all_files.push_back(full_path);
        if (has_video_ext(name)) {
            video_files.push_back(full_path);
        }
    }

    auto& result = !video_files.empty() ? video_files : all_files;
    std::sort(result.begin(), result.end());
    return result;
}

void stop_video() {
    video_stop_requested.store(true);
    furry.stop();
    uint32_t wait_start = pros::millis();
    while (video_playlist_running.load() && (pros::millis() - wait_start < 1000)) {
        pros::delay(5);
    }
    if (video_task) {
        delete video_task;
        video_task = nullptr;
    }
}

void start_video() {
    bool expected = false;
    if (video_playlist_running.compare_exchange_strong(expected, true)) {
        if (video_task) {
            delete video_task;
            video_task = nullptr;
        }
        video_stop_requested.store(false);
        video_task = new pros::Task([] {
            struct RunGuard {
                std::atomic<bool>& flag;
                ~RunGuard() { flag.store(false); }
            } guard{video_playlist_running};

            while (!pros::usd::is_installed() && !video_stop_requested.load()) {
                pros::delay(100);
            }
            if (video_stop_requested.load()) return;

            std::vector<std::string> files;
            for (int attempt = 0; attempt < 15 && !video_stop_requested.load(); ++attempt) {
                files = list_sd_root_files();
                if (!files.empty()) break;
                pros::delay(100);
            }
            if (video_stop_requested.load()) return;

            if (files.empty()) {
                pros::screen::set_pen(pros::Color::red);
                pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: No files found on SD root");
                return;
            }

            while (!video_stop_requested.load()) {
                bool played_any = false;
                for (const auto& file : files) {
                    if (video_stop_requested.load()) break;
                    if (furry.video(file.c_str(), false)) {
                        played_any = true;
                    }
                }
                if (!played_any) {
                    pros::delay(100);
                }
            }
        }, TASK_PRIORITY_DEFAULT - 1, TASK_STACK_DEPTH_DEFAULT * 2, "v5p_playlist");
    }
}
pros::Controller master (pros::E_CONTROLLER_MASTER);
pros::MotorGroup furry_1 ({11,12});
pros::MotorGroup furry_2 ({-9,-10});
pros::AIVision catgirl_datecter(2);
pros::MotorGroup dr4b ({5,6});
pros::MotorGroup aux_group ({14,-15}, pros::v5::MotorGears::green, pros::v5::MotorUnits::rotations);
pros::adi::Pneumatics air ('a',false);
pros::Motor spinerclaw (1);
pros::Optical catgirl_opti(7);
pros::Imu imu(3);
lemlib::ControllerSettings linearController(10, 0, 3, 3, 1, 100, 3, 500, 20);
lemlib::ControllerSettings angularController(2, 0, 10, 3, 1, 100, 3, 500, 0);
lemlib::Drivetrain furtrain(&furry_1,&furry_2,12.5, lemlib::Omniwheel::NEW_325,  200, 2);
lemlib::TrackingWheel left_tracking_wheel(&furry_1, lemlib::Omniwheel::NEW_325, -6.25, 200);
lemlib::TrackingWheel right_tracking_wheel(&furry_2, lemlib::Omniwheel::NEW_325, 6.25, 200);
lemlib::OdomSensors purrspeed(&left_tracking_wheel,&right_tracking_wheel,nullptr,nullptr,&imu );
lemlib::Chassis chassis(furtrain, linearController, angularController, purrspeed);
/**
 * A callback function for LLEMU's center button.
 *
 * When this callback is fired, it will toggle line 2 of the LCD text between
 * "I was pressed!" and nothing.
 */
void on_center_button() {
}

/**
 * Runs initialization code. This occurs as soon as the program is started.
 * 
 * All other competition modes are blocked by initialize; it is recommended
 * to keep execution time for this mode under a few seconds.
 */
void initialize() {
	start_video();
}
void disabled() {}

/**
 * Runs after initialize(), and before autonomous when connected to the Field
 * Management System or the VEX Competition Switch. This is intended for
 * competition-specific initialization routines, such as an autonomous selector
 * on the LCD.
 *
 * This task will exit when the robot is enabled and autonomous or opcontrol
 * starts.
 */
void competition_initialize() {
	start_video();
}
/**
 * Runs the user autonomous code. This function will be started in its own task
 * with the default priority and stack size whenever the robot is enabled via
 * the Field Management System or the VEX Competition Switch in the autonomous
 * mode. Alternatively, this function may be called in initialize or opcontrol
 * for non-competition testing purposes.
 *
 * If the robot is disabled or communications is lost, the autonomous task
 * will be stopped. Re-enabling the robot will restart the task, not re-start it
 * from where it left off.
 */
void autonomous() {
	stop_video();
	catgirl_opti.set_integration_time(20);
	catgirl_opti.set_led_pwm(100);
	aux_group.set_gearing_all(pros::MotorGears::green);
	aux_group.set_encoder_units_all(pros::MotorUnits::rotations);
	aux_group.set_brake_mode_all(pros::MotorBrake::hold);
	pros::delay(50);

	bool prev_detected = false;

	while (true) {
		double hue = catgirl_opti.get_hue();
		double sat = catgirl_opti.get_saturation();

		bool valid_color = std::isfinite(hue) && hue >= 0.0 && hue <= 360.0 &&
		                   (!std::isfinite(sat) || sat >= 0.20);

		bool reh = valid_color && (hue < 30.0 || hue > 330.0);
		bool bluh = valid_color && (hue > 180.0 && hue < 260.0);

		if ((reh || bluh) && !prev_detected) {
			double spins = reh ? 1.0 : 2.0;
			aux_group.tare_position_all();
			pros::delay(10);
			aux_group.move_absolute(spins, 200);
			uint32_t start = pros::millis();
			while (pros::millis() - start < 3000) {
				double pos = aux_group.get_position();
				if (std::isfinite(pos) && std::abs(pos - spins) <= 0.05) {
					break;
				}
				pros::delay(20);
			}
			prev_detected = true;
		} else if (!reh && !bluh) {
			prev_detected = false;
		}

		pros::delay(20);
	}
}
/**
 * Runs the operator control code. This function will be started in its own task
 * with the default priority and stack size whenever the robot is enabled via
 * the Field Management System or the VEX Competition Switch in the operator
 * control mode.
 *
 * If no competition control is connected, this function will run immediately
 * following initialize().
 *
 * If the robot is disabled or communications is lost, the
 * operator control task will be stopped. Re-enabling the robot will restart the
 * task, not resume it from where it left off.
 */
void opcontrol() {
	start_video();
	dr4b.set_brake_mode(pros::MotorBrake::hold);
	catgirl_datecter.reset();
	while (true) {
		int dr4b_up = master.get_digital(pros::E_CONTROLLER_DIGITAL_L1);
		int dr4b_down = master.get_digital(pros::E_CONTROLLER_DIGITAL_L2);
		int aux_right = master.get_digital(pros::E_CONTROLLER_DIGITAL_RIGHT);
		int aux_down = master.get_digital(pros::E_CONTROLLER_DIGITAL_DOWN);
		int girlcat = master.get_analog(pros::E_CONTROLLER_ANALOG_RIGHT_X);
		int spiner_cat = master.get_analog(pros::E_CONTROLLER_ANALOG_LEFT_Y) * 2;
		int air_go = master.get_digital_new_press(pros::E_CONTROLLER_DIGITAL_R1);
		int claw_go = master.get_digital_new_press(pros::E_CONTROLLER_DIGITAL_R2);
		static bool air_state = false;
		static bool claw_state = false;
        chassis.arcade(spiner_cat,girlcat);
		dr4b.move_voltage((dr4b_up - dr4b_down) * 12000);
		aux_group.move_voltage((aux_right - aux_down) * 12000);

		if (air_go) {
			air_state = !air_state;
			if (air_state) {
				air.extend();
			} else {
				air.retract();
			}
		}

		if (claw_go) {
			claw_state = !claw_state;
			if (claw_state) {
				spinerclaw.move_absolute(1098, 255);
			} else {
				spinerclaw.move_absolute(0, 255
			);
			}
		}

		pros::delay(20);
	}
}