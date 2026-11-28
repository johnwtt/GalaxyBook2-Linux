IPA_REG_VERSIONS := 3.1 3.5.1 4.2 4.5 4.7 4.9 4.11 5.0 5.5
GSI_REG_VERSIONS := 3.1 3.5.1 4.0 4.5 4.9 4.11 5.0
IPA_DATA_VERSIONS := 3.1 3.5.1 4.2 4.5 4.7 4.9 4.11 5.0 5.5

obj-m += ipa.o
ipa-y := ipa/ipa_main.o ipa/ipa_power.o ipa/ipa_reg.o ipa/ipa_mem.o \
	ipa/ipa_table.o ipa/ipa_interrupt.o ipa/gsi.o ipa/gsi_reg.o \
	ipa/gsi_trans.o ipa/ipa_gsi.o ipa/ipa_smp2p.o ipa/ipa_uc.o \
	ipa/ipa_endpoint.o ipa/ipa_cmd.o ipa/ipa_modem.o \
	ipa/ipa_resource.o ipa/ipa_qmi.o ipa/ipa_qmi_msg.o \
	ipa/ipa_sysfs.o
ipa-y += $(IPA_REG_VERSIONS:%=ipa/reg/ipa_reg-v%.o)
ipa-y += $(GSI_REG_VERSIONS:%=ipa/reg/gsi_reg-v%.o)
ipa-y += $(IPA_DATA_VERSIONS:%=ipa/data/ipa_data-v%.o)

ccflags-y += -I$(src)/ipa
