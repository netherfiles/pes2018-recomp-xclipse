package com.pes2017.recomp

/**
 * Estado de posse usado para escolher os nomes exibidos nos quatro botões
 * principais. UNKNOWN mostra o nome de ataque e, quando existir, o de defesa
 * como indicação secundária.
 */
enum class Possession {
    UNKNOWN,
    ATTACK,
    DEFENSE,
}

/** Direção reconhecida quando o jogador arrasta o dedo sobre um botão. */
enum class DragDirection {
    NONE,
    UP,
    DOWN,
    LEFT,
    RIGHT,
}

/** Um botão do controle virtual expresso no padrão XInput usado pelo runtime. */
data class ButtonBinding(
    val xinput: Int,
)

/** Nome de uma ação que aparece dentro de um botão. */
data class FaceAction(
    val name: String,
)

/** Ações disponíveis para um botão de face em ataque e em defesa. */
data class FaceButtonActions(
    val attack: FaceAction,
    val defense: FaceAction? = null,
)

/**
 * Correspondência entre as posições dos botões PlayStation e os bits XInput
 * recebidos pelo NativeBridge.
 *
 * Cross = A, Circle = B, Square = X e Triangle = Y.
 */
enum class Ps3Button(val xinput: Int) {
    CROSS(NativeBridge.A),
    CIRCLE(NativeBridge.B),
    SQUARE(NativeBridge.X),
    TRIANGLE(NativeBridge.Y),
}

/** Resultado que um gesto de arrastar pode acrescentar ao estado do controle. */
data class DragEffect(
    val buttons: Int = 0,
    val stickX: Float = 0f,
    val stickY: Float = 0f,
)

/**
 * Mapeamento central das ações dos controles de toque.
 *
 * Os gestos são deixados sem efeitos ativos nesta primeira etapa. O
 * TouchOverlayView já consegue detectar a direção do arrasto, mas nenhuma
 * ação adicional será enviada até que os efeitos sejam configurados aqui.
 */
object DragBindings {
    /** Distância mínima do ponto inicial para reconhecer um arrasto, em dp. */
    const val THRESHOLD_DP = 18f

    /**
     * Chave: ID do botão na tela + direção do arrasto.
     * Mantido vazio por enquanto para não ativar comandos não testados.
     */
    val effects: Map<Pair<String, DragDirection>, DragEffect> = emptyMap()

    /** Classifica o deslocamento do dedo em uma das quatro direções. */
    fun classify(dx: Float, dy: Float, threshold: Float): DragDirection {
        if (kotlin.math.hypot(dx, dy) < threshold) return DragDirection.NONE

        return if (kotlin.math.abs(dx) > kotlin.math.abs(dy)) {
            if (dx < 0f) DragDirection.LEFT else DragDirection.RIGHT
        } else {
            if (dy < 0f) DragDirection.UP else DragDirection.DOWN
        }
    }
}

/** Nomes e mapeamentos usados pelo layout e pela camada de toque. */
object ButtonActions {

    /** Corrida automática: mantém o botão RB/R1 pressionado. */
    val AUTO_RUN = ButtonBinding(NativeBridge.RB)

    private val faceActions: Map<String, FaceButtonActions> = mapOf(
        // Cross / A
        "a" to FaceButtonActions(
            attack = FaceAction("Passe"),
            defense = FaceAction("Pressão"),
        ),

        // Circle / B
        "b" to FaceButtonActions(
            attack = FaceAction("Cruzamento"),
            defense = FaceAction("Carrinho"),
        ),

        // Square / X
        "x" to FaceButtonActions(
            attack = FaceAction("Chute"),
        ),

        // Triangle / Y
        "y" to FaceButtonActions(
            attack = FaceAction("Passe em profundidade"),
        ),
    )

    /** Retorna as ações do botão de face identificado por seu ID no layout. */
    fun face(id: String): FaceButtonActions? = faceActions[id]
}
