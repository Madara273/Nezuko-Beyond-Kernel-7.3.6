/* SPDX-License-Identifier: GPL-2.0-only */

static const struct qmi_elem_info wds_modem_assisted_ka_start_resp_msg_v01_ei[];
static const struct qmi_elem_info wds_indication_register_resp_msg_v01_ei[];
static const struct qmi_elem_info wds_modem_assisted_ka_stop_resp_msg_v01_ei[];
static const struct qmi_elem_info wds_indication_register_req_msg_v01_ei[];
static const struct qmi_elem_info wds_modem_assisted_ka_start_req_msg_v01_ei[];
static const struct qmi_elem_info wds_modem_assisted_ka_stop_req_msg_v01_ei[];
static const struct qmi_elem_info wds_keep_alive_tcp_status_type_v01_ei[];
static const struct qmi_elem_info wds_keep_alive_tcp_payload_type_v01_ei[];
static const struct qmi_elem_info wds_modem_assisted_ka_status_ind_msg_v01_ei[];
static const struct qmi_elem_info wds_report_apn_msisdn_change_v01_ei[];
static const struct qmi_elem_info wds_report_apn_op_reserved_pco_list_v01_ei[];
static const struct qmi_elem_info wds_modem_assisted_ka_start_resp_msg_v01_ei[] = {
	{ 9, 1, 4, 0, 0x02, 0, qmi_response_type_v01_ei },
	{ 1, 1, 1, 0, 0x10, 4, NULL },
	{ 5, 1, 4, 0, 0x10, 8, NULL },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_indication_register_resp_msg_v01_ei[] = {
	{ 9, 1, 4, 0, 0x02, 0, qmi_response_type_v01_ei },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_modem_assisted_ka_stop_resp_msg_v01_ei[] = {
	{ 9, 1, 4, 0, 0x02, 0, qmi_response_type_v01_ei },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_indication_register_req_msg_v01_ei[] = {
	{ 3, 1, 1, 0, 0x10, 1, NULL },
	{ 3, 1, 1, 0, 0x11, 3, NULL },
	{ 3, 1, 1, 0, 0x12, 5, NULL },
	{ 3, 1, 1, 0, 0x13, 7, NULL },
	{ 3, 1, 1, 0, 0x14, 9, NULL },
	{ 3, 1, 1, 0, 0x15, 11, NULL },
	{ 3, 1, 1, 0, 0x17, 13, NULL },
	{ 3, 1, 1, 0, 0x18, 15, NULL },
	{ 3, 1, 1, 0, 0x19, 17, NULL },
	{ 3, 1, 1, 0, 0x1a, 19, NULL },
	{ 3, 1, 1, 0, 0x1b, 21, NULL },
	{ 3, 1, 1, 0, 0x1c, 23, NULL },
	{ 3, 1, 1, 0, 0x1d, 25, NULL },
	{ 3, 1, 1, 0, 0x1e, 27, NULL },
	{ 3, 1, 1, 0, 0x1f, 29, NULL },
	{ 3, 1, 1, 0, 0x20, 31, NULL },
	{ 3, 1, 1, 0, 0x21, 33, NULL },
	{ 3, 1, 1, 0, 0x22, 35, NULL },
	{ 9, 1, 152, 0, 0x23, 37, wds_report_apn_op_reserved_pco_list_v01_ei },
	{ 9, 1, 152, 0, 0x24, 190, wds_report_apn_msisdn_change_v01_ei },
	{ 3, 1, 1, 0, 0x25, 343, NULL },
	{ 1, 1, 1, 0, 0x27, 346, NULL },
	{ 3, 1, 1, 0, 0x27, 347, NULL },
	{ 3, 1, 1, 0, 0x28, 349, NULL },
	{ 3, 1, 1, 0, 0x29, 351, NULL },
	{ 3, 1, 1, 0, 0x2a, 353, NULL },
	{ 3, 1, 1, 0, 0x2b, 355, NULL },
	{ 3, 1, 1, 0, 0x2c, 357, NULL },
	{ 3, 1, 1, 0, 0x2d, 359, NULL },
	{ 3, 1, 1, 0, 0x2e, 361, NULL },
	{ 3, 1, 1, 0, 0x2f, 363, NULL },
	{ 3, 1, 1, 0, 0x30, 365, NULL },
	{ 3, 1, 1, 0, 0x31, 367, NULL },
	{ 3, 1, 1, 0, 0x32, 369, NULL },
	{ 3, 1, 1, 0, 0x33, 371, NULL },
	{ 3, 1, 1, 0, 0x34, 373, NULL },
	{ 3, 1, 1, 0, 0x35, 375, NULL },
	{ 3, 1, 1, 0, 0x36, 377, NULL },
	{ 3, 1, 1, 0, 0x37, 379, NULL },
	{ 3, 1, 1, 0, 0x38, 381, NULL },
	{ 3, 1, 1, 0, 0x39, 383, NULL },
	{ 3, 1, 1, 0, 0x3a, 385, NULL },
	{ 3, 1, 1, 0, 0x3b, 387, NULL },
	{ 3, 1, 1, 0, 0x3c, 389, NULL },
	{ 3, 1, 1, 0, 0x3d, 391, NULL },
	{ 3, 1, 1, 0, 0x3e, 393, NULL },
	{ 3, 1, 1, 0, 0x3f, 395, NULL },
	{ 3, 1, 1, 0, 0x40, 397, NULL },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_modem_assisted_ka_start_req_msg_v01_ei[] = {
	{ 8, 1, 4, 0, 0x01, 0, NULL },
	{ 1, 1, 1, 0, 0x10, 4, NULL },
	{ 5, 1, 4, 0, 0x10, 8, NULL },
	{ 1, 1, 1, 0, 0x11, 12, NULL },
	{ 5, 1, 4, 0, 0x11, 16, NULL },
	{ 1, 1, 1, 0, 0x12, 20, NULL },
	{ 3, 16, 1, 2, 0x12, 21, NULL },
	{ 1, 1, 1, 0, 0x13, 37, NULL },
	{ 5, 1, 4, 0, 0x13, 40, NULL },
	{ 1, 1, 1, 0, 0x14, 44, NULL },
	{ 3, 16, 1, 2, 0x14, 45, NULL },
	{ 1, 1, 1, 0, 0x15, 61, NULL },
	{ 4, 1, 2, 0, 0x15, 62, NULL },
	{ 1, 1, 1, 0, 0x16, 64, NULL },
	{ 4, 1, 2, 0, 0x16, 66, NULL },
	{ 1, 1, 1, 0, 0x17, 68, NULL },
	{ 10, 151, 1, 0, 0x17, 69, NULL },
	{ 1, 1, 1, 0, 0x18, 220, NULL },
	{ 3, 1, 1, 0, 0x18, 224, NULL },
	{ 1, 1, 1, 0, 0x19, 228, NULL },
	{ 5, 1, 4, 0, 0x19, 232, NULL },
	{ 1, 1, 1, 0, 0x1a, 236, NULL },
	{ 9, 1, 16, 0, 0x1a, 240, wds_keep_alive_tcp_status_type_v01_ei },
	{ 1, 1, 1, 0, 0x1b, 256, NULL },
	{ 9, 1, 202, 0, 0x1b, 257, wds_keep_alive_tcp_payload_type_v01_ei },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_modem_assisted_ka_stop_req_msg_v01_ei[] = {
	{ 5, 1, 4, 0, 0x01, 0, NULL },
	{ 1, 1, 1, 0, 0x10, 4, NULL },
	{ 8, 1, 4, 0, 0x10, 8, NULL },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_keep_alive_tcp_status_type_v01_ei[] = {
	{ 5, 1, 4, 0, 0x00, 0, NULL },
	{ 5, 1, 4, 0, 0x00, 4, NULL },
	{ 5, 1, 4, 0, 0x00, 8, NULL },
	{ 5, 1, 4, 0, 0x00, 12, NULL },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_keep_alive_tcp_payload_type_v01_ei[] = {
	{ 2, 1, 1, 0, 0x00, 0, NULL },
	{ 3, 100, 1, 2, 0x00, 1, NULL },
	{ 2, 1, 1, 0, 0x00, 101, NULL },
	{ 3, 100, 1, 2, 0x00, 102, NULL },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_modem_assisted_ka_status_ind_msg_v01_ei[] = {
	{ 8, 1, 4, 0, 0x01, 0, NULL },
	{ 5, 1, 4, 0, 0x02, 4, NULL },
	{ 1, 1, 1, 0, 0x10, 8, NULL },
	{ 8, 1, 4, 0, 0x10, 12, NULL },
	{ 1, 1, 1, 0, 0x11, 16, NULL },
	{ 5, 1, 4, 0, 0x11, 20, NULL },
	{ 1, 1, 1, 0, 0x12, 24, NULL },
	{ 9, 1, 16, 0, 0x12, 28, wds_keep_alive_tcp_status_type_v01_ei },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_report_apn_msisdn_change_v01_ei[] = {
	{ 3, 1, 1, 0, 0x10, 0, NULL },
	{ 10, 151, 1, 0, 0x11, 1, NULL },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
static const struct qmi_elem_info wds_report_apn_op_reserved_pco_list_v01_ei[] = {
	{ 3, 1, 1, 0, 0x10, 0, NULL },
	{ 10, 151, 1, 0, 0x11, 1, NULL },
	{ 0, 0, 0, 0, 0x00, 0, NULL },
};
