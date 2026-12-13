if(CONFIG_TOGKEY_LED_TOGGLE)
  target_sources(app PRIVATE
    src/behaviors/behavior_togkey_led.c
    src/behaviors/behavior_togkey_flash.c)
endif()