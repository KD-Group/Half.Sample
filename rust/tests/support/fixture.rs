use std::{
    fs::{self, OpenOptions},
    io::{self, BufRead, Write},
    thread,
    time::Duration,
};

fn main() {
    let scenario = std::env::args().nth(1).unwrap_or_else(|| "normal".into());
    let mut commands = OpenOptions::new()
        .create(true)
        .append(true)
        .open("commands.txt")
        .unwrap();
    let mut selected = String::new();
    let mut dumped = false;
    let mut replayed = false;
    let mut canceled = false;
    let mut mode = "threshold_accumulation".to_owned();
    let mut polls = 0;
    for line in io::stdin().lock().lines() {
        let line = line.unwrap();
        writeln!(commands, "{line}").unwrap();
        let mut tokens = line.split_whitespace();
        match tokens.next().unwrap() {
            "simple_test" => println!("success = True"),
            "set_sampler" => {
                selected = tokens.next().unwrap().to_owned();
                assert!(matches!(selected.as_str(), "real_sampler" | "mock_sampler"));
                println!("sampler_name = \"{selected}\"");
            }
            "get_sampler" => {
                assert!(!selected.is_empty());
                let readback = if scenario == "mock-readback-real" {
                    "real_sampler"
                } else {
                    &selected
                };
                println!("sampler_name = \"{readback}\"");
            }
            "set_sampler_value" => {
                assert_eq!(selected, "mock_sampler");
                assert_eq!(tokens.next(), Some("mock_noise"));
                assert_eq!(tokens.next(), Some("0.1"));
                let noise = if scenario == "wrong-noise" { 0.0 } else { 0.1 };
                println!("mock_noise = {noise:.6}");
            }
            "to_measure" | "to_dump" => {
                assert!(!selected.is_empty());
                if scenario == "hang-once" && !std::path::Path::new("hung.txt").exists() {
                    fs::write("hung.txt", "1").unwrap();
                    loop {
                        thread::sleep(Duration::from_secs(1));
                    }
                }
                polls = 0;
                canceled = false;
                replayed = false;
                dumped = line.starts_with("to_dump ");
                if dumped {
                    let path = tokens.next().unwrap();
                    fs::write(path, "raw acquisition").unwrap();
                }
                mode = tokens.last().unwrap().to_owned();
                let interval = if scenario == "buffered" { 0.05 } else { 200000.0 };
                println!("sampling_interval = {interval}\nsampling_length_per_sample = 201\nsampling_time = 1\nmeasuring = True");
            }
            "to_sampling_progress" => {
                polls += 1;
                let measuring = if polls < 2 || scenario == "cancel" {
                    "True"
                } else {
                    "False"
                };
                println!(
                    "planned_seconds = 40.000000\nelapsed_seconds = 0.123456\ncompleted_cycles = 0\ntarget_cycles = 2\nsuccessful_reads = 1\nlate_reads = 0\nmeasuring = {measuring}"
                );
            }
            "to_cancel_sampling" => canceled = true,
            "is_measuring" => println!("measuring = {}", if canceled { "False" } else { "True" }),
            "to_process" => {
                assert!(dumped);
                let path = tokens.next().unwrap();
                assert_eq!(fs::read_to_string(path).unwrap(), "raw acquisition");
                assert_eq!(tokens.next(), Some(mode.as_str()));
                replayed = true;
            }
            "to_query" => {
                assert!(polls >= 2);
                let operation = if dumped { "to_dump" } else { "to_measure" };
                let actual_mode = if scenario == "wrong-mode" {
                    "independent_cycle"
                } else {
                    &mode
                };
                let sample_succeeded = scenario != "failed-acquisition";
                let acquisition_mode = if scenario == "buffered" { "buffered_ai" } else { "instant_ai" };
                println!(
                    "measuring = False\nwaveform_processing_mode = \"{actual_mode}\"\nacquisition_mode = \"{acquisition_mode}\"\ndiagnostic_operation = \"{operation}\"\ndiagnostic_sampling_success = {}\ncancelled = False",
                    if sample_succeeded { "True" } else { "False" }
                );
                if !sample_succeeded {
                    println!(
                        "success = False\nmessage = \"error_device_io_time_out\"\nerror_category = \"read\"\nretryable = True"
                    );
                } else if dumped && !replayed {
                    println!(
                        "success = False\nmessage = \"fit_not_identifiable\"\nerror_category = \"fit\"\nretryable = False"
                    );
                } else {
                    let wave = if scenario == "nonfinite" {
                        "[0.400,NaN,1.000,1.000,]"
                    } else {
                        "[0.400,0.700,1.000,1.000,]"
                    };
                    println!(
                        "success = True\nerror_category = \"\"\nretryable = False\nwave_interval = 50000.000000\nsampling_interval = 200000.000000\ntau = 800.000000\nw = -0.800000\nb = 1.200000\nloss = 0.001000\nwave = {wave}"
                    );
                }
            }
            command => panic!("Unexpected command {command}"),
        }
        println!("EOF");
        io::stdout().flush().unwrap();
    }
}
