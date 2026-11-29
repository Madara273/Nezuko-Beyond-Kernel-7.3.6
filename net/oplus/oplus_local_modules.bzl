load("//build/kernel/kleaf:kernel.bzl", "ddk_headers")
load("//build/kernel/oplus:oplus_modules_define.bzl", "define_oplus_ddk_module", "oplus_ddk_get_kernel_version", "oplus_ddk_get_target", "oplus_ddk_get_variant")
load("//build/kernel/oplus:oplus_modules_dist.bzl", "ddk_copy_to_dist_dir")

def define_oplus_local_modules():
    target = oplus_ddk_get_target()
    variant  = oplus_ddk_get_variant()
    kernel_version = oplus_ddk_get_kernel_version()
    kernel_build_variant = "{}_{}".format(target, variant)

    if target == "canoe" :
        ko_oem_qmi_deps = [
            "//soc-repo:{}/drivers/soc/qcom/qmi_helpers".format(kernel_build_variant)
        ]
    else :
        ko_oem_qmi_deps = []



    define_oplus_ddk_module(
        name = "oplus_network_app_monitor",
        srcs = native.glob([
            "**/*.h",
            "oplus_apps_monitor/oplus_apps_monitor.c",
            "oplus_apps_monitor/oplus_apps_power_monitor.c",
        ]),
        includes = ["."],
    )

    define_oplus_ddk_module(
        name = "oplus_network_dns_hook",
        srcs = native.glob([
            "**/*.h",
            "oplus_dns_hook/oplus_dns_hook.c",
        ]),
        includes = ["."],
    )

    define_oplus_ddk_module(
        name = "oplus_network_game_first",
        srcs = native.glob([
            "**/*.h",
            "oplus_game_first/oplus_game_first.c",
        ]),
        includes = ["."],
    )

    define_oplus_ddk_module(
        name = "oplus_network_qr_scan",
        srcs = native.glob([
            "**/*.h",
            "oplus_qr_scan/oplus_qr_scan.c",
        ]),
        includes = ["."],
    )


    define_oplus_ddk_module(
        name = "oplus_network_stats_calc",
        srcs = native.glob([
            "**/*.h",
            "oplus_stats_calc/oplus_stats_calc.c",
        ]),
        includes = ["."],
    )



    define_oplus_ddk_module(
        name = "oplus_network_oem_qmi",
        srcs = native.glob([
            "**/*.h",
            "oplus_network_oem_qmi/oem_qmi_client.c",
        ]),
        ko_deps = ko_oem_qmi_deps,
        conditional_defines = {
            "qcom":  ["QCOM_PLATFORM"],
        },
        includes = ["."],
    )

    define_oplus_ddk_module(
        name = "oplus_network_esim",
        srcs = native.glob([
            "**/*.h",
            "oplus_network_esim/oplus_network_esim.c",
        ]),
        ko_deps = [
            "//vendor/oplus/kernel/network:oplus_network_oem_qmi",
        ],
        conditional_defines = {
            "qcom":  ["QCOM_PLATFORM"],
        },
        includes = ["."],
    )

    define_oplus_ddk_module(
        name = "oplus_network_sim_detect",
        srcs = native.glob([
            "**/*.h",
            "oplus_network_sim_detect/sim_detect.c",
        ]),
        ko_deps = [
            "//vendor/oplus/kernel/network:oplus_network_oem_qmi",
        ],
        conditional_defines = {
            "qcom":  ["QCOM_PLATFORM"],
        },
        includes = ["."],
    )


    ddk_headers(
        name = "config_headers",
        hdrs  = native.glob([
            "**/*.h",
        ]),
        includes = ["."],
    )

    ddk_copy_to_dist_dir(
        name = "oplus_network",
        module_list = [
            "oplus_network_data_module",
            "oplus_network_linkpower_module",
            "oplus_network_app_monitor",
            "oplus_network_dns_hook",
            "oplus_network_vnet",
            "oplus_network_game_first",
            "oplus_network_qr_scan",
            "oplus_network_score",
            "oplus_network_stats_calc",
            "oplus_network_rf_cable_monitor",
            "oplus_network_oem_qmi",
            "oplus_network_esim",
            "oplus_network_sim_detect",
            "oplus_network_tuning",
        ],
    )

    # Restored SM8845 network providers and their consumers share one MODPOST.
    define_oplus_ddk_module(
        name = "oplus_bsp_ex_gpio",
        srcs = ["oplus_bsp_ex_gpio/oplus_bsp_ex_gpio.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_icc_mcu",
        srcs = ["oplus_icc_mcu/oplus_icc_mcu.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_702_satellite",
        srcs = ["oplus_network_702_satellite/oplus_network_702_satellite.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_data_module",
        srcs = ["oplus_network_data_module/data_main.c", "oplus_network_data_module/comm_netlink/comm_netlink.c", "oplus_network_data_module/comm_netlink/protobuf-c.c", "oplus_network_data_module/proto-src/netlink_msg.pb-c.c", "oplus_network_data_module/dpi/dpi_core.c", "oplus_network_data_module/dpi/log_stream.c", "oplus_network_data_module/dpi/tmgp_sgame.c", "oplus_network_data_module/dpi/heytap_market.c", "oplus_network_data_module/cls_dpi/cls_dpi.c", "oplus_network_data_module/dpi/recovered_apps.c", "oplus_network_data_module/dpi/dpi_packet_extensions.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_dns_cache",
        srcs = ["oplus_network_dns_cache/oplus_network_dns_cache.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_dns_optimizer",
        srcs = ["oplus_network_dns_optimizer/oplus_dns_optimizer_main.c", "oplus_network_dns_optimizer/oplus_dns_resolv.c", "oplus_network_dns_optimizer/oplus_dns_race.c", "oplus_network_dns_optimizer/oplus_dns_reserve.c", "oplus_network_dns_optimizer/oplus_dns_rtx.c", "oplus_network_dns_optimizer/oplus_dns_fast_retransmit.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_fast_bwe",
        srcs = ["oplus_network_fast_bwe/oplus_network_fast_bwe.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_kernel_state_monitor",
        srcs = ["oplus_network_kernel_state_monitor/oplus_network_kernel_state_monitor.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_linkpower_module",
        srcs = ["oplus_network_linkpower_module/linkpower_main.c", "oplus_network_linkpower_module/linkpower_netlink/linkpower_netlink.c", "oplus_network_linkpower_module/sk_pid_hook/sk_pid_hook.c", "oplus_network_linkpower_module/sk_pid_hook/sk_lookup.c", "oplus_network_linkpower_module/force_proxy/force_proxy.c", "oplus_network_linkpower_module/audio_stream_control/audio_stream_control.c", "oplus_network_linkpower_module/system_state_monitor/system_state_monitor.c", "oplus_network_linkpower_module/data_wakeup_hook/data_wakeup_hook.c", "oplus_network_linkpower_module/heartbeat_proxy/qualcomm/heartbeat_proxy_qcom.c", "oplus_network_linkpower_module/qrtr_hook/qrtr_hook.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
        local_defines = ["QCOM_PLATFORM"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_rf_cable_monitor",
        srcs = ["oplus_network_rf_cable_monitor/oplus_network_rf_cable_monitor.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_satellite",
        srcs = ["oplus_network_satellite/oplus_network_satellite.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_satellite_hl7603",
        srcs = ["oplus_network_satellite_hl7603/oplus_network_satellite_hl7603.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_satellite_rpc",
        srcs = ["oplus_network_satellite_rpc/oplus_network_satellite_rpc.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_satellite_rsmc",
        srcs = ["oplus_network_satellite_rsmc/rsmc_chiptype_select.c", "oplus_network_satellite_rsmc/x801/rsmc_device_x801.c", "oplus_network_satellite_rsmc/x801/rsmc_msg_loop_x801.c", "oplus_network_satellite_rsmc/x801/rsmc_spi_x801.c", "oplus_network_satellite_rsmc/x801/rsmc_start_x801.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_sched",
        srcs = ["oplus_network_sched/oplus_network_sched.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_score",
        srcs = ["oplus_network_score/oplus_score.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_sk_predict",
        srcs = ["oplus_network_sk_predict/oplus_network_sk_predict.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_snapshot",
        srcs = ["oplus_network_snapshot/oplus_network_snapshot.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_tcpdump_enhance",
        srcs = ["oplus_network_tcpdump_enhance/oplus_network_tcpdump_enhance.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_tuning",
        srcs = ["oplus_network_tuning/tuning_main.c", "oplus_network_tuning/oplus_tcp_congest_control/oplus_tcp_congest_control.c", "oplus_network_tuning/oplus_tcp_congest_control/oplus_bbr.c", "oplus_network_tuning/oplus_tcp_congest_control/oplus_cubic.c", "oplus_network_tuning/oplus_tcp_congest_control/oplus_win_minmax.c", "oplus_network_tuning/oplus_tcp_syn/oplus_tcp_syn.c", "oplus_network_tuning/oplus_dev_check/oplus_dev_check.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_vip_task",
        srcs = ["oplus_network_vip_task/oplus_network_vip_task.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
    define_oplus_ddk_module(
        name = "oplus_network_vnet",
        srcs = ["oplus_network_vnet/oplus_network_vnet.c"],
        includes = [".", "oplus_network_data_module/include", "oplus_network_data_module/proto-src"],
    )
