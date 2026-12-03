idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES orb_hal orb_web ui nvs_flash orb_net svc
)
