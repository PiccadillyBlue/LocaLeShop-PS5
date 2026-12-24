    .section .rodata

    .balign 16
    .global localeshop_icon_data
    .global localeshop_icon_end
localeshop_icon_data:
    .incbin "assets/icon0.png"
localeshop_icon_end:

    .balign 16
    .global localeshop_web_index_data
    .global localeshop_web_index_end
localeshop_web_index_data:
    .incbin "../server/web/index.html"
localeshop_web_index_end:

    .balign 16
    .global localeshop_web_app_data
    .global localeshop_web_app_end
localeshop_web_app_data:
    .incbin "../server/web/app.js"
localeshop_web_app_end:

    .balign 16
    .global localeshop_web_styles_data
    .global localeshop_web_styles_end
localeshop_web_styles_data:
    .incbin "../server/web/styles.css"
localeshop_web_styles_end:
