package com.pes2017.recomp

/**
 * Estado de posse usado para escolher os nomes exibidos nos quatro botões
 * principais.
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

/** Um botão do controle virtual expresso no padrão XInput. */
data class ButtonBinding(
    val xinput: Int,
)

/** Nome de uma ação que aparece dentro de um botão. */
data class FaceAction(
    val name: String,
)

/** Ações disponíveis para um botão de face em ataque e defesa. */
data class FaceButtonActions(
    val attack: FaceAction,
    val defense: FaceAction? = null,
)

/**
 * Correspondência entre as posições dos botões PlayStation e os bits XInput.
 */
enum class Ps3Button(val xinput: Int) {
    CROSS(NativeBridge.A),
    CIRCLE(NativeBridge.B),
    SQUARE(NativeBridge.X),
    TRIANGLE(NativeBridge.Y),
}

/** Resultado que um gesto de arrastar acrescenta ao estado do controle. */
data class DragEffect(
    val buttons: Int = 0,
    val leftTrigger: Int = 0,
    val rightTrigger: Int = 0,
    val stickX: Float = 0f,
    val stickY: Float = 0f,
)

/**
 * Mapeamento central das ações de arrastar.
 *
 * ATENÇÃO: os modificadores LB e RT precisam ser testados no jogo
 * para confirmar que correspondem às ações pretendidas.
 */
object DragBindings {

    const val THRESHOLD_DP = 20f

    val effects: Map<Pair<String, DragDirection>, DragEffect> = mapOf(
        // Chute arrastado para cima: LB + X.
        ("x" to DragDirection.UP) to DragEffect(
            buttons = NativeBridge.LB,
        ),

        // Chute arrastado para os lados: RT + X.
        ("x" to DragDirection.LEFT) to DragEffect(
            rightTrigger = 255,
        ),
        ("x" to DragDirection.RIGHT) to DragEffect(
            rightTrigger = 255,
        ),

        // Passe em profundidade arrastado para cima: LB + Y.
        ("y" to DragDirection.UP) to DragEffect(
            buttons = NativeBridge.LB,
        ),
    )

    /** Classifica o deslocamento do dedo em uma das quatro direções. */
    fun classify(
        dx: Float,
        dy: Float,
        threshold: Float,
    ): DragDirection {
        if (kotlin.math.hypot(dx, dy) < threshold) {
            return DragDirection.NONE
        }

        return if (kotlin.math.abs(dx) > kotlin.math.abs(dy)) {
            if (dx < 0f) DragDirection.LEFT else DragDirection.RIGHT
        } else {
            if (dy < 0f) DragDirection.UP else DragDirection.DOWN
        }
    }
}

/** Nomes e mapeamentos usados pelo layout e pela camada de toque. */
object ButtonActions {

    /** Corrida automática: mantém RB/R1 pressionado. */
    val AUTO_RUN = ButtonBinding(NativeBridge.RB)

    private val faceActions: Map<String, FaceButtonActions> = mapOf(

        "a" to FaceButtonActions(
            attack = FaceAction("PASSE"),
            defense = FaceAction("MARCAR"),
        ),

        "b" to FaceButtonActions(
            attack = FaceAction("CRUZAMENTO"),
            defense = FaceAction("CARRINHO"),
        ),

        "x" to FaceButtonActions(
            attack = FaceAction("CHUTE"),
            defense = FaceAction("MARCAR COM OUTRO JOGADOR"),
        ),

        "y" to FaceButtonActions(
            attack = FaceAction("PASSE EM PROFUNDIDADE"),
            defense = FaceAction("SAIR COM GOLEIRO"),
        ),
    )

    /** Retorna as ações do botão identificado pelo ID no layout. */
    fun face(id: String): FaceButtonActions? = faceActions[id]

    /** Rótulos fixos dos comandos auxiliares. */
    fun fixedLabel(id: String): String? = when (id) {
        "rt" -> "REFINADO"
        "lb" -> "TROCAR"
        else -> null
    }
}
